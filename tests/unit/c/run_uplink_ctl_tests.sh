#!/bin/sh
# The document owner's verbs for the control plane (the link design, sections
# 7 and 8; ADR-0055), judged on what lands on disk:
#   check          the document's rules, and its settings against the plugin's
#                  own manifest - every key declared, a password never there,
#                  every value of its field's type and bounds
#   plugins        what the page may learn of the installed packages: every
#                  directory with the runner's own verdict, and for a valid one
#                  the fields its manifest declares
#   confirm        keep an open trial: the engine's socket first, and the same
#                  file work by hand when it is silent
#   undo-pending   put an open trial back on the disk - the previous document,
#                  the secrets, and the two files rendered again - which is the
#                  boot path's step and the engine's undo job in one
# No kernel, no device: every path is inside a temp directory.
# Usage: tests/unit/c/run_uplink_ctl_tests.sh [cc]
set -eu

ROOT=${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)}
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/common -I$ROOT/src/v5netd -I$ROOT/src/v5uplink"

checks=0
failures=0
ok() { checks=$((checks + 1)); }
bad() { checks=$((checks + 1)); failures=$((failures + 1)); printf 'FAIL %s\n' "$*"; }
summary() { printf 'test_uplink_ctl: %d checks, %d failures\n' "$checks" "$failures"; }

# The runner links OpenSSL for its broker (ADR-0054): a venue with none cannot
# build it (need: openssl), and says so instead of passing.
. "$ROOT/tests/unit/c/openssl_flags.sh"
if ! openssl_flags; then
    printf 'test_uplink_ctl: SKIP the venue has no OpenSSL for the broker in v5uplink (need: openssl)\n'
    summary
    exit 0
fi

venue=$(mktemp -d "${TMPDIR:-/tmp}/uplink-ctl.XXXXXX")
trap 'rm -rf "$venue"' EXIT
mkdir -p "$OUT"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/src/v5uplink/v5uplink.c" "$ROOT/src/v5uplink/uplinkdoc.c" \
    "$ROOT/src/v5uplink/uplinkplan.c" "$ROOT/src/v5uplink/pluginproto.c" \
    "$ROOT/src/v5uplink/pluginseccomp.c" "$ROOT/src/v5uplink/pluginsandbox.c" \
    "$ROOT/src/v5uplink/pluginmanifest.c" \
    "$ROOT/src/v5uplink/pluginredact.c" "$ROOT/src/v5uplink/pluginbroker.c" \
    "$ROOT/src/common/lg_codec.c" \
    "$ROOT/src/v5netd/netjson.c" "$ROOT/src/common/lg_util.c" "$ROOT/src/common/lg_ipc.c" \
    "$ROOT/src/common/lg_json.c" $SSL_CFLAGS $SSL_LIBS -o "$OUT/v5uplink-ctl-host"
# shellcheck disable=SC2086
"$CC" $CFLAGS "$ROOT/tests/unit/c/uplink_sock_stub.c" -o "$OUT/uplink-sock-stub"
TOOL="$OUT/v5uplink-ctl-host"

ETC=$venue/etc
GOOD=$venue/secrets/uplink/wan/good
OTHER=$venue/secrets/uplink/wan/other
mkdir -p "$ETC" "$venue/run" "$venue/plugins" "$GOOD" "$OTHER"

# The one package: valid, with a field of each type the page renders.
mkdir -p "$venue/plugins/good"
printf '%s' '{"schema":"v5.uplink.plugin.v1","id":"good","name":"Good plugin","version":"1.2.3","entry":"main.lua","capabilities":{"http":true},"fields":[{"key":"username","type":"string","label":{"en":"User name","zh":"用户名"},"required":true},{"key":"password","type":"password","label":{"en":"Password"},"required":true},{"key":"session_ttl_s","type":"integer","label":{"en":"Session lifetime (s)"},"min":60,"max":3600,"default":600}]}' \
    > "$venue/plugins/good/plugin.json"
printf '%s\n' 'return nil' > "$venue/plugins/good/main.lua"

doc() { # doc TEXT
    printf '%s\n' "$1" > "$ETC/uplink.json"
}
doc_plugin() { # doc_plugin PLUGIN SETTINGS
    printf '%s\n' "{\"schema\":\"v5.uplink.doc.v1\",\"links\":{\"wan\":{\"address\":{\"mode\":\"none\"},\"login\":{\"mode\":\"plugin\",\"plugin\":\"$1\",\"settings\":$2}}}}" \
        > "$ETC/uplink.json"
}

check() { # check NAME EXPECTED ACTUAL
    ok
    if [ "$2" != "$3" ]; then
        bad "$1: expected [$2] got [$3]"
    fi
}
has() { # has NAME FILE PIECE
    ok
    if ! grep -qF -- "$3" "$2" 2>/dev/null; then
        bad "$1: $2 does not say [$3]: $(head -c 300 "$2" 2>/dev/null)"
    fi
}
text_is() { # text_is NAME FILE TEXT (the file, without its last newline)
    check "$1" "$3" "$(cat "$2" 2>/dev/null)"
}
present() { # present NAME FILE yes|no
    check "$1" "$3" "$([ -e "$2" ] && echo yes || echo no)"
}

# verb VERB [FLAGS...]: run the tool from the venue's paths, the defaults first
# so a case's own flag is the one that counts, and nothing on stdin. Sets rc,
# and says (its whole output).
verb() {
    rc=0
    "$TOOL" --doc "$ETC/uplink.json" --plugins-dir "$venue/plugins" \
        --secrets-dir "$venue/secrets" --run-dir "$venue/run" --log "$venue/audit.log" \
        --state-socket "$venue/no.sock" --web-socket "$venue/no.sock" "$@" \
        < "${stdin:-/dev/null}" > "$venue/out" 2>&1 || rc=$?
    says=$(cat "$venue/out")
}
fed() { # fed FILE VERB [FLAGS...]: the same, with FILE on stdin
    stdin=$1
    shift
    verb "$@"
    unset stdin
}

# --- check: the document's rules, then the plugin's own ------------------------
DOC_NONE='{"schema":"v5.uplink.doc.v1","links":{"wan":{"address":{"mode":"none"},"login":{"mode":"none"}}}}'
doc "$DOC_NONE"
verb check
check "the smallest document is one the box takes" 0 "$rc"

# The manifest wants a password, which is never in the document: sent on
# stdin, as the engine sends it, or already in its file.
doc_plugin good '{"username":"alice"}'
verb check
check "a required password neither sent nor on the disk is refused" 1 "$rc"
has "and names the field" "$venue/out" '"password" is required and is not set'
printf '%s' '{"password":"secret-one"}' > "$venue/secrets.json"
fed "$venue/secrets.json" check --secrets-stdin
check "one sent on stdin is taken" 0 "$rc"
present "and the check wrote no file: that is the engine's step" "$GOOD/password" no
printf '%s' '{"password":"secret-one"}' > "$venue/secrets.json"
fed "$venue/secrets.json" check
check "without the flag nothing is read from stdin: the password is still out" 1 "$rc"
printf '%s' '{"password":"ab"}' > "$venue/secrets.json"
fed "$venue/secrets.json" check --secrets-stdin
check "one sent, too short, is refused" 1 "$rc"
has "with the rule of a secret file" "$venue/out" 'the password for "password" is under 4 bytes'
printf '%s' '{"token":"x"}' > "$venue/secrets.json"
fed "$venue/secrets.json" check --secrets-stdin
check "a secret the manifest does not declare is refused" 1 "$rc"
has "and names it" "$venue/out" 'the secrets have "token", which the manifest does not declare'
printf '%s' '{"username":"ann"}' > "$venue/secrets.json"
fed "$venue/secrets.json" check --secrets-stdin
check "a string sent as a secret is refused: its place is the document" 1 "$rc"
printf 'not json' > "$venue/secrets.json"
fed "$venue/secrets.json" check --secrets-stdin
check "secrets that are not a JSON object are refused" 1 "$rc"
printf 'old-pass\n' > "$GOOD/password"
verb check
check "a document whose settings suit the manifest" 0 "$rc"
check "and its password is in its file" "old-pass" "$(cat "$GOOD/password")"

doc_plugin good '{"username":"alice","nope":1}'
verb check
check "a key the manifest does not declare is refused" 1 "$rc"
has "and the reason is the manifest's" "$venue/out" 'settings has "nope", which the manifest does not declare'

doc_plugin good '{"username":"alice","password":"in-the-document"}'
verb check
check "a password in the document is refused" 1 "$rc"
has "and the reason says where a password lives" "$venue/out" 'a password is never in the document'

doc_plugin good '{"session_ttl_s":600}'
verb check
check "a required field with no value is refused" 1 "$rc"
has "and names the field" "$venue/out" '"username" is required and has no default'

doc_plugin good '{"username":"alice","session_ttl_s":5}'
verb check
check "a value outside its bounds is refused" 1 "$rc"
has "with the bounds" "$venue/out" '"session_ttl_s" is not a whole number from 60 to 3600'

doc_plugin nobody '{"username":"alice"}'
verb check
check "a login that names no installed package is refused" 1 "$rc"
has "and names the package" "$venue/out" 'plugins/nobody'

doc '{"schema":"v5.uplink.doc.v1","links":{"wan":{"address":{"mode":"none"},"login":{"mode":"hook","cmd":"example"}}}}'
verb check
check "the retired hook mode is refused" 1 "$rc"
has "and the refusal names the mode" "$venue/out" 'login.mode'

doc '{"schema":"v5.uplink.doc.v1","links":{"wan":{"address":{"mode":"nonsense"},"login":{"mode":"none"}}}}'
verb check
check "a document against its own rules is refused" 1 "$rc"

# --- default: the image's own document -----------------------------------------
verb default
check "the image default is one answer" 0 "$rc"
text_is "enabled, unaddressed, no login - as its owner writes it" "$venue/out" \
    '{"schema":"v5.uplink.doc.v1","links":{"wan":{"enable":true,"address":{"mode":"none"},"login":{"mode":"none"}}}}'
text_is "and the document in place is not touched" "$ETC/uplink.json" \
    '{"schema":"v5.uplink.doc.v1","links":{"wan":{"address":{"mode":"nonsense"},"login":{"mode":"none"}}}}'

# --- canon: the document as its owner writes it --------------------------------
# Every default said, one order: what the control plane stores, so that two
# documents which say the same network are the same bytes.
doc '{"schema":"v5.uplink.doc.v1","links":{"wan":{"login":{"mode":"plugin","plugin":"good","interval_s":600},"address":{"mode":"dhcp"}}}}'
verb canon
check "a document that omits its defaults is one the box takes" 0 "$rc"
text_is "and is written with every default said, in its owner's order" "$venue/out" \
    '{"schema":"v5.uplink.doc.v1","links":{"wan":{"enable":true,"address":{"mode":"dhcp","metric":100},"login":{"mode":"plugin","plugin":"good","interval_s":600,"settings":{}}}}}'
doc '{"schema":"v5.uplink.doc.v1","links":{"wan":{"address":{"mode":"static","address":"198.51.100.10","prefix":24,"gateway":"198.51.100.1","dns":["198.51.100.53"],"mtu":1400},"login":{"mode":"plugin","plugin":"good","settings":{"username":"alice"}}}}}'
verb canon
check "a full document is taken too" 0 "$rc"
text_is "with only its order and its defaults changed" "$venue/out" \
    '{"schema":"v5.uplink.doc.v1","links":{"wan":{"enable":true,"address":{"mode":"static","address":"198.51.100.10","prefix":24,"gateway":"198.51.100.1","dns":["198.51.100.53"],"mtu":1400,"metric":100},"login":{"mode":"plugin","plugin":"good","interval_s":300,"settings":{"username":"alice"}}}}}'
present "and nothing else is written: the document in place stays as it was" "$ETC/uplink.json.prev" no
doc '{"schema":"v5.uplink.doc.v1","links":{"wan":{"address":{"mode":"nonsense"}}}}'
verb canon
check "a document against its rules is refused" 1 "$rc"
has "with the rule" "$venue/out" 'address.mode'

# --- plugins: what the page may learn -----------------------------------------
mkdir -p "$venue/plugins/bad" "$venue/plugins/elsewhere"
printf 'return nil\n' > "$venue/plugins/bad/main.lua"
printf '%s' '{"schema":"v5.uplink.plugin.v1","id":"elsewhere","version":"1.0.0","entry":"main.lua","links":["wifi"]}' \
    > "$venue/plugins/elsewhere/plugin.json"
printf 'return nil\n' > "$venue/plugins/elsewhere/main.lua"
printf '#!/bin/sh\n' > "$venue/plugins/oldhook"          # the old path's program: a file, not a package
chmod 0755 "$venue/plugins/oldhook"
verb plugins
check "the listing is one answer" 0 "$rc"
has "its schema" "$venue/out" '"schema":"v5.uplink.plugins.v1"'
check "three packages, and a file is not one" 3 "$(grep -o '"id":' "$venue/out" | wc -l | tr -d ' ')"
has "a package with no manifest, greyed, with its reason" "$venue/out" \
    '"id":"bad","name":"bad","version":"-","ok":false,"reason":"plugin.json is missing"'
has "a package for another link, greyed, with its reason" "$venue/out" '"id":"elsewhere","name":"elsewhere","version":"-","ok":false,"reason":'
has "a valid package: its name, its version, and its fields as its manifest declares them" "$venue/out" \
    '"id":"good","name":"Good plugin","version":"1.2.3","ok":true,"fields":[{"key":"username","type":"string","label":{"en":"User name","zh":"用户名"},"required":true}'
has "a password is a field of its own type, never a value" "$venue/out" '"type":"password"'
check "and only a valid package shows its fields" 1 "$(grep -o '"fields":' "$venue/out" | wc -l | tr -d ' ')"
lacks_it() { # a piece that must not be there at all
    ok
    if grep -qF -- "$3" "$2"; then
        bad "$1: $2 says [$3]"
    fi
}
lacks_it "the old path's program is not listed" "$venue/out" 'oldhook'
check "by id: bad, elsewhere, good" "bad elsewhere good" \
    "$(grep -o '"id":"[a-z]*"' "$venue/out" | cut -d'"' -f4 | tr '\n' ' ' | sed 's/ $//')"
verb plugins --plugins-dir "$venue/not-yet"
check "a directory that is not there yet is no error: nothing is installed" 0 "$rc"
text_is "an empty listing, and nothing else" "$venue/out" \
    '{"schema":"v5.uplink.plugins.v1","plugins":[],"more":false}'
i=0
while [ "$i" -lt 17 ]; do                # more packages than one listing holds
    mkdir -p "$venue/plugins/p$i"
    i=$((i + 1))
done
verb plugins
check "sixteen are listed" 16 "$(grep -o '"id":' "$venue/out" | wc -l | tr -d ' ')"
has "and the listing says there are more" "$venue/out" '"more":true'
rm -rf "$venue"/plugins/p[0-9]*
verb plugins
has "with room for all, it says so too" "$venue/out" '"more":false'

# --- the files of a trial -------------------------------------------------------
DOC_PREV='{"schema":"v5.uplink.doc.v1","links":{"wan":{"address":{"mode":"dhcp"},"login":{"mode":"none"}}}}'
DOC_TRIAL='{"schema":"v5.uplink.doc.v1","links":{"wan":{"address":{"mode":"static","address":"198.51.100.10","prefix":24,"gateway":"198.51.100.1"},"login":{"mode":"plugin","plugin":"good","settings":{"username":"alice"}}}}}'
PENDING='{"schema":"v5.control.pending.v1","domain":"uplink","changed":["address","login"],"secrets_added":["uplink/wan/good/token","../outside"]}'
trial_files() { # what an open trial leaves beside the document, on a clean slate
    no_trial
    doc "$DOC_PREV"
    mv "$ETC/uplink.json" "$ETC/uplink.json.prev"
    doc "$DOC_TRIAL"
    printf '%s\n' "$PENDING" > "$ETC/uplink.json.pending"
    printf 'new-pass\n' > "$GOOD/password"
    printf 'old-pass\n' > "$GOOD/password.prev"
    printf 'made-by-the-trial\n' > "$GOOD/token"
    printf 'new-key\n' > "$OTHER/key"
    printf 'old-key\n' > "$OTHER/key.prev"
    printf 'outside\n' > "$venue/outside"
    : > "$ETC/wan.env"
    : > "$ETC/uplink.env"
}
engine() { # engine [err]: the stub on the venue's socket. Sets stub.
    "$OUT/uplink-sock-stub" "$venue/web.sock" "$venue/asked.log" "$@" > "$venue/stub.out" 2>&1 &
    stub=$!
    i=0
    while [ ! -S "$venue/web.sock" ] && [ "$i" -lt 100 ]; do
        i=$((i + 1))
        sleep 0.02
    done
}
stop_engine() {
    kill "$stub" 2>/dev/null || true
    wait "$stub" 2>/dev/null || true
    rm -f "$venue/web.sock"
}
no_trial() { # what a closed trial, kept or undone, leaves behind
    rm -f "$ETC/uplink.json.pending" "$ETC/uplink.json.pending.confirmed" \
        "$ETC/uplink.json.pending.undone" "$ETC/uplink.json.prev" \
        "$GOOD/password.prev" "$OTHER/key.prev"
}

# --- confirm -------------------------------------------------------------------
trial_files
verb confirm
check "with no engine to answer, the verb keeps the trial by hand" 0 "$rc"
present "the record is renamed .confirmed" "$ETC/uplink.json.pending.confirmed" yes
present "and .pending is gone" "$ETC/uplink.json.pending" no
present "the previous document goes" "$ETC/uplink.json.prev" no
present "and so does every secret's .prev" "$GOOD/password.prev" no
present "the other plugin's too" "$OTHER/key.prev" no
text_is "the document in force does not move" "$ETC/uplink.json" "$DOC_TRIAL"
text_is "nor does the secret" "$GOOD/password" "new-pass"
text_is "nor a secret the trial made" "$GOOD/token" "made-by-the-trial"

trial_files
engine
verb confirm --web-socket "$venue/web.sock"
check "an engine that answers OK keeps the trial: the verb did nothing" 0 "$rc"
has "it was asked, by name" "$venue/asked.log" 'CONFIRM uplink'
present "the record is the engine's to rename" "$ETC/uplink.json.pending" yes
present "and the previous document is still there" "$ETC/uplink.json.prev" yes
present "with every secret's .prev" "$GOOD/password.prev" yes
stop_engine

trial_files
engine err
verb confirm --web-socket "$venue/web.sock"
check "an engine that refuses is believed" 1 "$rc"
present "and nothing is done by hand" "$ETC/uplink.json.pending" yes
stop_engine

trial_files
engine mute
verb confirm --web-socket "$venue/web.sock" --wait-ms 300
check "an engine that takes the line and stays silent: the verb does the file work itself" 0 "$rc"
has "it was asked all the same" "$venue/asked.log" 'CONFIRM uplink'
present "and the record is renamed by hand" "$ETC/uplink.json.pending.confirmed" yes
stop_engine

no_trial
doc "$DOC_NONE"
verb confirm
check "no trial open: the verb says so and does nothing" 1 "$rc"
has "in so many words" "$venue/out" 'no trial is open'

# --- undo-pending: the previous document, back and rendered --------------------
trial_files
verb undo-pending
check "the file work is done" 0 "$rc"
text_is "the previous document is back" "$ETC/uplink.json" "$DOC_PREV"
present "and its .prev is gone" "$ETC/uplink.json.prev" no
text_is "an overwritten secret is back" "$GOOD/password" "old-pass"
present "its .prev is gone" "$GOOD/password.prev" no
present "a secret the trial first made is removed" "$GOOD/token" no
text_is "another plugin's secret is back too" "$OTHER/key" "old-key"
present "with its .prev gone" "$OTHER/key.prev" no
text_is "a file outside the secrets tree is untouched: the record is read, not obeyed" "$venue/outside" "outside"
has "the two files are rendered from the previous document" "$ETC/wan.env" 'WAN_MODE=dhcp'
has "and the login half with it" "$ETC/uplink.env" 'UPLINK_ENABLE=0'
present "the record waits for the engine as .undone" "$ETC/uplink.json.pending.undone" yes
present "and is no longer .pending" "$ETC/uplink.json.pending" no
lacks_it "a previous document came back, so the record does not say otherwise" \
    "$ETC/uplink.json.pending.undone" 'no_previous'

# With no .prev beside the record nothing is deleted: the previous document is
# lost, or something else already put it back.
trial_files
rm -f "$ETC/uplink.json.prev"
verb undo-pending
check "the file work is done" 0 "$rc"
text_is "the document in place stays" "$ETC/uplink.json" "$DOC_TRIAL"
text_is "a secret stays" "$GOOD/password" "new-pass"
text_is "a secret the trial made stays" "$GOOD/token" "made-by-the-trial"
present "every .prev stays" "$GOOD/password.prev" yes
has "what is in place is rendered" "$ETC/wan.env" 'WAN_MODE=static'
present "and the record says .undone" "$ETC/uplink.json.pending.undone" yes
text_is "saying there was no previous document, for the row the engine writes" \
    "$ETC/uplink.json.pending.undone" \
    '{"schema":"v5.control.pending.v1","domain":"uplink","changed":["address","login"],"secrets_added":["uplink/wan/good/token","../outside"],"no_previous":true}'
present "and no temporary file is left" "$ETC/uplink.json.pending.tmp" no

no_trial
doc "$DOC_NONE"
: > "$ETC/wan.env"
verb undo-pending
check "no trial open: nothing to do" 0 "$rc"
present "no record is made" "$ETC/uplink.json.pending.undone" no
check "and nothing was rendered" 0 "$(wc -c < "$ETC/wan.env" | tr -d ' ')"

summary
[ "$failures" -eq 0 ]
