#!/bin/sh
# Build and run the libmipc, lg6151m-modemd FSM and query-decoder host unit tests.
# Usage: tests/unit/c/run_libmipc_tests.sh [cc]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/libmipc -I$ROOT/src/lg6151m-modemd"

mkdir -p "$OUT"
# A binary from an earlier run must not stand in for one this run failed to build.
rm -f "$OUT"/test_libmipc "$OUT"/test_modem_fsm "$OUT"/test_modemd_query
rm -f "$OUT"/test_modemdoc "$OUT"/test_netagent "$OUT"/test_sms "$OUT"/test_lg6151m_mdboot "$OUT"/lg6151m-mdboot "$OUT"/test_lg6151m_rpcd
rm -f "$OUT"/test_sms_pdu "$OUT"/test_mdsvc
rm -f "$OUT"/lg6151m-rpcd "$OUT"/lg6151m-mdfs "$OUT"/test_lg6151m_mdfs

# Every build first, in flight, then the binaries in their order: built one
# after another the nine compiles were this suite's whole cost (2026-11-28).
# A binary that did not appear is the failure, said by the compiler itself.
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC \
    "$ROOT/src/libmipc/mipc_frame.c" \
    "$ROOT/src/libmipc/mipc_port.c" \
    "$ROOT/src/libmipc/mipc_ccci.c" \
    "$ROOT/src/libmipc/mipc_chan.c" \
    "$ROOT/tests/unit/c/test_libmipc.c" \
    -o "$OUT/test_libmipc" &

# shellcheck disable=SC2086
"$CC" $CFLAGS $INC \
    "$ROOT/src/lg6151m-modemd/modem_fsm.c" \
    "$ROOT/tests/unit/c/test_modem_fsm.c" \
    -o "$OUT/test_modem_fsm" &

# shellcheck disable=SC2086
"$CC" $CFLAGS $INC \
    "$ROOT/src/libmipc/mipc_frame.c" \
    "$ROOT/src/lg6151m-modemd/modemd_query.c" \
    "$ROOT/tests/unit/c/test_modemd_query.c" \
    -o "$OUT/test_modemd_query" &

# The cellular control document (ADR-0032): pure parsing and the wire values.
# shellcheck disable=SC2086
"$CC" $CFLAGS -I"$ROOT/src/common" $INC \
    "$ROOT/src/libmipc/mipc_frame.c" \
    "$ROOT/src/common/lg_json.c" \
    "$ROOT/src/lg6151m-modemd/modemdoc.c" \
    "$ROOT/tests/unit/c/test_modemdoc.c" \
    -o "$OUT/test_modemdoc" &

# SMS codec, AT parser and multipart reassembler.
# shellcheck disable=SC2086
"$CC" $CFLAGS -I"$ROOT/src/common" $INC \
    "$ROOT/src/common/lg_json.c" \
    "$ROOT/src/lg6151m-modemd/sms.c" \
    "$ROOT/tests/unit/c/test_sms.c" \
    -o "$OUT/test_sms" &

# SMS in PDU mode: the default alphabet both ways, SMS-SUBMIT and SMS-DELIVER.
# shellcheck disable=SC2086
"$CC" $CFLAGS -I"$ROOT/src/common" $INC \
    "$ROOT/src/common/lg_json.c" \
    "$ROOT/src/lg6151m-modemd/sms.c" \
    "$ROOT/src/lg6151m-modemd/sms_pdu.c" \
    "$ROOT/tests/unit/c/test_sms_pdu.c" \
    -o "$OUT/test_sms_pdu" &

# The modem's own services: the MIPC codecs, the IMS decision (mdsvc), and
# the AT answer's result code (lg_at_final, which every AT exchange shares).
# shellcheck disable=SC2086
"$CC" $CFLAGS -I"$ROOT/src/common" $INC \
    "$ROOT/src/common/lg_json.c" \
    "$ROOT/src/common/lg_util.c" \
    "$ROOT/src/libmipc/mipc_frame.c" \
    "$ROOT/src/lg6151m-modemd/sms.c" \
    "$ROOT/src/lg6151m-modemd/sms_pdu.c" \
    "$ROOT/src/lg6151m-modemd/mdsvc.c" \
    "$ROOT/tests/unit/c/test_mdsvc.c" \
    -o "$OUT/test_mdsvc" &

# NetAgent MIPC wire codec (ADR-0047).
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC \
    "$ROOT/src/libmipc/mipc_frame.c" \
    "$ROOT/src/lg6151m-modemd/netagent.c" \
    "$ROOT/tests/unit/c/test_netagent.c" \
    -o "$OUT/test_netagent" &

# shellcheck disable=SC2086
"$CC" $CFLAGS -I"$ROOT/src/lg6151m-mdboot" \
    "$ROOT/src/lg6151m-mdboot/mdboot.c" \
    "$ROOT/src/lg6151m-mdboot/ccb.c" \
    "$ROOT/src/lg6151m-mdboot/monitor.c" \
    "$ROOT/tests/unit/c/test_lg6151m_mdboot.c" \
    -o "$OUT/test_lg6151m_mdboot" &

# Compile the lg6151m-mdboot entry point on the host so option parsing and warning-free
# compilation stay covered without touching /dev/ccci_monitor.
# shellcheck disable=SC2086
"$CC" $CFLAGS -I"$ROOT/src/lg6151m-mdboot" \
    "$ROOT/src/lg6151m-mdboot/mdboot.c" \
    "$ROOT/src/lg6151m-mdboot/ccb.c" \
    "$ROOT/src/lg6151m-mdboot/monitor.c" \
    "$ROOT/src/lg6151m-mdboot/lg6151m-mdboot.c" \
    -o "$OUT/lg6151m-mdboot" &

# shellcheck disable=SC2086
"$CC" $CFLAGS -I"$ROOT/src/common" -I"$ROOT/src/lg6151m-rpcd" \
    "$ROOT/src/common/lg_ccci.c" \
    "$ROOT/src/lg6151m-rpcd/rpc_msg.c" \
    "$ROOT/src/lg6151m-rpcd/drdi.c" \
    "$ROOT/src/common/port_write.c" \
    "$ROOT/tests/unit/c/test_lg6151m_rpcd.c" \
    -o "$OUT/test_lg6151m_rpcd" &

# The responder's own translation unit: it has a main(), so no unit test can
# link it, and the bench window (--window anon) plus the option table live
# there. Compiling it here and asking it for its version keeps a break in that
# file out of the image.
# shellcheck disable=SC2086
"$CC" $CFLAGS -I"$ROOT/src/common" -I"$ROOT/src/lg6151m-rpcd" \
    "$ROOT/src/common/lg_ccci.c" \
    "$ROOT/src/common/port_write.c" \
    "$ROOT/src/lg6151m-rpcd/rpc_msg.c" \
    "$ROOT/src/lg6151m-rpcd/drdi.c" \
    "$ROOT/src/lg6151m-rpcd/lg6151m-rpcd.c" \
    -o "$OUT/lg6151m-rpcd" -pthread &

# The file service's translation unit has a main() as well, and its parse table
# is what decides which role a cell runs. Compile it and prove the two bench
# flags reach the node open instead of the usage line: the daemon has no
# --help, so an unknown option exits 5 and a known one exits 2 on a node that
# cannot be opened.
# shellcheck disable=SC2086
"$CC" $CFLAGS -I"$ROOT/src/common" -I"$ROOT/src/lg6151m-mdfs" \
    "$ROOT/src/common/lg_ccci.c" \
    "$ROOT/src/lg6151m-mdfs/fs_msg.c" \
    "$ROOT/src/lg6151m-mdfs/fs_serve.c" \
    "$ROOT/src/lg6151m-mdfs/fs_serve_dir.c" \
    "$ROOT/src/lg6151m-mdfs/fs_serve_find.c" \
    "$ROOT/src/lg6151m-mdfs/fs_binregion.c" \
    "$ROOT/src/common/port_write.c" \
    "$ROOT/src/lg6151m-mdfs/lg6151m-mdfs.c" \
    -o "$OUT/lg6151m-mdfs" -pthread &

# shellcheck disable=SC2086
"$CC" $CFLAGS -I"$ROOT/src/common" -I"$ROOT/src/lg6151m-mdfs" \
    "$ROOT/src/common/lg_ccci.c" \
    "$ROOT/src/lg6151m-mdfs/fs_msg.c" \
    "$ROOT/src/lg6151m-mdfs/fs_serve.c" \
    "$ROOT/src/lg6151m-mdfs/fs_serve_dir.c" \
    "$ROOT/src/lg6151m-mdfs/fs_serve_find.c" \
    "$ROOT/src/lg6151m-mdfs/fs_binregion.c" \
    "$ROOT/src/common/port_write.c" \
    "$ROOT/tests/unit/c/test_lg6151m_mdfs.c" \
    -o "$OUT/test_lg6151m_mdfs" &

wait
for binary in test_libmipc test_modem_fsm test_modemd_query test_modemdoc test_netagent test_sms test_sms_pdu test_mdsvc \
              test_lg6151m_mdboot lg6151m-mdboot test_lg6151m_rpcd lg6151m-rpcd lg6151m-mdfs test_lg6151m_mdfs; do
    [ -x "$OUT/$binary" ] || { echo "run_libmipc_tests: a build failed, $binary is missing" >&2; exit 1; }
done

"$OUT/test_libmipc"
"$OUT/test_modem_fsm"
"$OUT/test_modemd_query"
"$OUT/test_modemdoc"
"$OUT/test_netagent"
"$OUT/test_sms"
"$OUT/test_sms_pdu"
"$OUT/test_mdsvc"
"$OUT/test_lg6151m_mdboot"
"$OUT/lg6151m-mdboot" --version | sed 's/^/lg6151m-mdboot host build: /'
"$OUT/lg6151m-mdboot" --dry-run >/dev/null
printf 'md1:4 | md2:n/a\n' > "$OUT/md_ready_state"
"$OUT/lg6151m-mdboot" --state-file "$OUT/md_ready_state" --monitor "$OUT/no-such-node" | grep -q 'already md1:4'
"$OUT/test_lg6151m_rpcd"
"$OUT/lg6151m-rpcd" --version | sed 's/^/lg6151m-rpcd host build: /'
"$OUT/lg6151m-mdfs" --version | sed 's/^/lg6151m-mdfs host build: /'
for flag in --no-wait --no-status-node; do
    rc=0
    "$OUT/lg6151m-mdfs" "$flag" --node "$OUT/no-such-node" >/dev/null 2>&1 || rc=$?
    [ "$rc" = 2 ] || { echo "FAIL lg6151m-mdfs $flag: exit $rc, wanted 2 (node open)" >&2; exit 1; }
done
"$OUT/test_lg6151m_mdfs"
