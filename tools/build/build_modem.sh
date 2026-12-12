#!/bin/sh
# Build the V5 modem binaries for aarch64 musl. Run inside WSL/Linux.
#
# v5modemd        - CCCI/MIPC control plane and the data-call dial
# v5modem-nvram   - the NVRAM/CCCI readiness shim (marker emitter)
# v5mdboot        - the CCCI modem bootstrap that replaced vendor ccci_mdinit
# v5rpcd          - the CCCI RPC responder for the three user-space op ids
# v5mdfs          - the CCCI file-service daemon (replaces vendor ccci_fsd)
#
# All of them are static, so they run from the read-only rootfs without a loader.
set -eu

ROOT="${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
CROSS_BIN="${CROSS_BIN:-$ROOT/_local/toolchains/aarch64-linux-musl-cross/bin}"
if [ -d "$CROSS_BIN" ]; then
    export PATH="$CROSS_BIN:$PATH"
fi
CC="${CC:-aarch64-linux-musl-gcc}"
OUT="${OUT:-$ROOT/_local/build/p1/bin}"
CFLAGS="${CFLAGS:--std=c11 -Os -static -ffunction-sections -fdata-sections -Wall -Wextra -Werror}"
if [ "${V5_REPRODUCIBLE:-0}" = "1" ] || [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    CFLAGS="$CFLAGS -ffile-prefix-map=$ROOT=/src -fdebug-prefix-map=$ROOT=/src -frandom-seed=v5"
    LD_EXTRA="-Wl,--build-id=none"
    export TZ=UTC LC_ALL=C
else
    LD_EXTRA=""
fi
INC="-I$ROOT/src/common -I$ROOT/src/libmipc -I$ROOT/src/lg6151m-modemd -I$ROOT/src/lg6151m-mdboot -I$ROOT/src/lg6151m-rpcd -I$ROOT/src/lg6151m-mdfs"

mkdir -p "$OUT"
PIDS=""

$CC $CFLAGS $INC -Wl,--gc-sections $LD_EXTRA -o "$OUT/v5modemd" \
    "$ROOT/src/common/lg_ipc.c" "$ROOT/src/common/lg_sink_v5.c" "$ROOT/src/common/lg_util.c" "$ROOT/src/common/lg_json.c" \
    "$ROOT/src/libmipc/mipc_ccci.c" "$ROOT/src/libmipc/mipc_chan.c" \
    "$ROOT/src/libmipc/mipc_datacall.c" "$ROOT/src/libmipc/mipc_frame.c" \
    "$ROOT/src/libmipc/mipc_port.c" \
    "$ROOT/src/lg6151m-modemd/lg6151m-modemd.c" "$ROOT/src/lg6151m-modemd/modemd_query.c" \
    "$ROOT/src/lg6151m-modemd/modem_fsm.c" "$ROOT/src/lg6151m-modemd/modemdoc.c" \
    "$ROOT/src/lg6151m-modemd/netagent.c" "$ROOT/src/lg6151m-modemd/netagent_run.c" \
    "$ROOT/src/lg6151m-modemd/mdsvc.c" "$ROOT/src/lg6151m-modemd/sms.c" "$ROOT/src/lg6151m-modemd/sms_pdu.c" &
PIDS="$PIDS $!"

$CC $CFLAGS $INC -Wl,--gc-sections $LD_EXTRA -o "$OUT/v5modem-nvram" \
    "$ROOT/src/lg6151m-modemd/nvram_ready.c" "$ROOT/src/lg6151m-modemd/nvram_ready_main.c" &
PIDS="$PIDS $!"

$CC $CFLAGS $INC -Wl,--gc-sections $LD_EXTRA -o "$OUT/v5mdboot" \
    "$ROOT/src/lg6151m-mdboot/mdboot.c" "$ROOT/src/lg6151m-mdboot/ccb.c" \
    "$ROOT/src/lg6151m-mdboot/monitor.c" "$ROOT/src/lg6151m-mdboot/lg6151m-mdboot.c" &
PIDS="$PIDS $!"

$CC $CFLAGS $INC -Wl,--gc-sections $LD_EXTRA -o "$OUT/v5rpcd" \
    "$ROOT/src/common/lg_ccci.c" "$ROOT/src/common/port_write.c" \
    "$ROOT/src/lg6151m-rpcd/rpc_msg.c" \
    "$ROOT/src/lg6151m-rpcd/drdi.c" "$ROOT/src/lg6151m-rpcd/lg6151m-rpcd.c" &
PIDS="$PIDS $!"

$CC $CFLAGS $INC -Wl,--gc-sections $LD_EXTRA -o "$OUT/v5mdfs" \
    "$ROOT/src/common/lg_ccci.c" "$ROOT/src/lg6151m-mdfs/fs_msg.c" \
    "$ROOT/src/lg6151m-mdfs/fs_serve.c" "$ROOT/src/lg6151m-mdfs/fs_binregion.c" \
    "$ROOT/src/common/port_write.c" \
    "$ROOT/src/lg6151m-mdfs/lg6151m-mdfs.c" &
PIDS="$PIDS $!"

fail=0
for pid in $PIDS; do
    wait "$pid" || fail=1
done
[ "$fail" = 0 ] || exit 1

# The device-side bring-up script rides in the same staging directory:
# rootfs_release.py --bin-dir installs every regular file there as /usr/sbin.
install -m 0755 "$ROOT/src/lg6151m-modem/lg6151m-modem-up.sh" "$OUT/lg6151m-modem-up.sh"

for bin in v5modemd v5modem-nvram v5mdboot v5rpcd v5mdfs; do
    if ! file "$OUT/$bin" | grep -q 'ARM aarch64'; then
        echo "not an aarch64 binary: $OUT/$bin" >&2
        exit 1
    fi
done
sha256sum "$OUT/v5modemd" "$OUT/v5modem-nvram" "$OUT/v5mdboot" "$OUT/v5rpcd" "$OUT/v5mdfs"
