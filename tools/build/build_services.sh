#!/bin/sh
# Build V5 C services for aarch64 musl. Run inside WSL/Linux.
#
# P1 delivered v5state and v5logd prototypes. P2 keeps those output names and
# paths, and adds v5super, v5health, v5cfg, and v5ctl. Every binary is a static
# aarch64 executable so it runs on the read-only rootfs without a loader.
set -eu

ROOT="${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
CROSS_BIN="${CROSS_BIN:-$ROOT/_local/toolchains/aarch64-linux-musl-cross/bin}"
if [ -d "$CROSS_BIN" ]; then
    export PATH="$CROSS_BIN:$PATH"
fi
CC="${CC:-aarch64-linux-musl-gcc}"
OUT="${OUT:-$ROOT/_local/build/p1/bin}"

mkdir -p "$OUT"
CFLAGS="${CFLAGS:--std=c11 -Os -static -ffunction-sections -fdata-sections -Wall -Wextra -Werror}"
if [ "${V5_REPRODUCIBLE:-0}" = "1" ] || [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    CFLAGS="$CFLAGS -ffile-prefix-map=$ROOT=/src -fdebug-prefix-map=$ROOT=/src -frandom-seed=v5"
    LDFLAGS="${LDFLAGS:--Wl,--build-id=none}"
    export TZ=UTC LC_ALL=C
else
    LDFLAGS="${LDFLAGS:-}"
fi
INC="-I$ROOT/src/common -I$ROOT/src/v5state -I$ROOT/src/v5logd -I$ROOT/src/v5super -I$ROOT/src/v5health -I$ROOT/src/v5cfg -I$ROOT/src/v5ctl \
    -I$ROOT/src/v5disk -I$ROOT/src/lg6151m-led -I$ROOT/src/lg6151m-hwmon -I$ROOT/src/v5timed -I$ROOT/src/v5fw \
    -I$ROOT/src/v5webd -I$ROOT/src/v5probe -I$ROOT/src/lg6151m-keyd -I$ROOT/src/v5wdog -I$ROOT/src/lg6151m-fan"

COMMON="\
    $ROOT/src/common/lg_util.c \
    $ROOT/src/common/lg_json.c \
    $ROOT/src/common/lg_ipc.c \
    $ROOT/src/common/lg_sink_v5.c \
    $ROOT/src/common/lg_proc.c \
    $ROOT/src/common/lg_manifest.c \
    $ROOT/src/common/lg_backoff.c"

PIDS=""
build() {
    name="$1"
    shift
    # shellcheck disable=SC2086
    "$CC" $CFLAGS $INC -Wl,--gc-sections $LDFLAGS -o "$OUT/$name" $COMMON "$@" &
    PIDS="$PIDS $!"
}

wait_all() {
    fail=0
    for pid in $PIDS; do
        wait "$pid" || fail=1
    done
    [ "$fail" = 0 ] || exit 1
}

build v5state "$ROOT/src/v5state/v5state_core.c" "$ROOT/src/v5state/v5state.c"
build v5logd  "$ROOT/src/v5logd/v5logd_core.c"  "$ROOT/src/v5logd/v5logd.c"
build v5super "$ROOT/src/v5super/v5super_core.c" "$ROOT/src/v5super/v5super.c"
build v5health "$ROOT/src/v5health/v5health_core.c" "$ROOT/src/v5health/snapshot.c" \
    "$ROOT/src/v5health/v5health.c"
build v5cfg "$ROOT/src/v5cfg/v5cfg_core.c" "$ROOT/src/v5cfg/v5cfg.c"
build v5ctl "$ROOT/src/v5cfg/v5cfg_core.c" "$ROOT/src/v5ctl/v5ctl.c"
# v5disk enforces the /data storage budget (configs/storage/classes.tsv); its
# policy, its open-handle scan and its journal are separate translation units so
# the host tests can check them without a filesystem.
build v5disk "$ROOT/src/v5disk/v5disk.c" "$ROOT/src/v5disk/storage_core.c" \
    "$ROOT/src/v5disk/open_files.c" "$ROOT/src/v5disk/journal.c" \
    "$ROOT/src/v5disk/pin_file.c"
# The hardware surface (2026-11-17): the panel policy, the telemetry reader
# and the time service - display and measurement daemons with pure cores.
build v5led "$ROOT/src/lg6151m-led/lg6151m-led_core.c" "$ROOT/src/lg6151m-led/lg6151m-led.c"
build v5hwmon "$ROOT/src/lg6151m-hwmon/hwmon_core.c" "$ROOT/src/lg6151m-hwmon/lg6151m-hwmon.c"
# v5fw is the firewall control's schedule (port-surface.md F4): it runs
# `v5nft status` on a cadence, publishes fw.ruleset_ok and re-applies a drifted
# set behind a budget. Its judgement is a pure core so the host test can judge
# every answer v5nft gives.
build v5fw "$ROOT/src/v5fw/fw_core.c" "$ROOT/src/v5fw/v5fw.c"
build v5timed "$ROOT/src/v5timed/time_core.c" "$ROOT/src/v5timed/v5timed.c"
# v5probe answers the two liveness questions a process row cannot (2026-11-23):
# does the resolver answer, and does the SSH port speak ssh. It blocks only its
# own loop, never the health plane's.
build v5probe "$ROOT/src/v5probe/probe_core.c" "$ROOT/src/v5probe/v5probe.c"
# v5sha256 is not a daemon: it is the update chain's hasher (ADR-0025).
# busybox's sha256sum measured 2.0 MB/s on the box (2026-11-20) and one
# apply hashes ~400 MB, so the chain asks the kernel's crypto API through
# AF_ALG instead. It is built here because this is where the image's C
# binaries are built and gated (static, aarch64).
build v5sha256 "$ROOT/src/v5sha/v5sha.c"
# The gateway GUI (ADR-0026): one static process serves HTTPS, the API and the
# bundle. It links libv5cfg for the user document and owns no domain fact.
#
# It is the image's only TLS endpoint (ADR-0028), so it is the only binary that
# links the crypto stack. The sysroot comes from tools/build/openssl_build.sh;
# a missing one is an error here, not a silent cleartext build.
OPENSSL="${OPENSSL:-$ROOT/_local/build/p1/sysroot}"
if [ ! -f "$OPENSSL/lib/libssl.a" ] || [ ! -f "$OPENSSL/lib/libcrypto.a" ]; then
    echo "v5webd needs OpenSSL: run tools/build/openssl_build.sh (looked in $OPENSSL)" >&2
    exit 1
fi
# The wget https helper (ADR-0040): BusyBox spawns `openssl s_client`, so the
# app has to be in the image. A sysroot built before ADR-0040 has no app, and
# that is an error rather than a silently https-less image.
if [ ! -x "$OPENSSL/bin/openssl" ]; then
    echo "wget's https helper is missing: rerun tools/build/openssl_build.sh (looked for $OPENSSL/bin/openssl)" >&2
    exit 1
fi
cp "$OPENSSL/bin/openssl" "$OUT/openssl"
chmod 0755 "$OUT/openssl"
build v5webd "$ROOT/src/v5webd/web_core.c" "$ROOT/src/v5webd/cred.c" \
    "$ROOT/src/v5webd/reap.c" "$ROOT/src/v5webd/tls.c" "$ROOT/src/v5webd/upstream.c" \
    "$ROOT/src/v5webd/sshkeys.c" "$ROOT/src/v5webd/v5webd.c" "$ROOT/src/v5cfg/v5cfg_core.c" \
    -I"$OPENSSL/include" -L"$OPENSSL/lib" -lssl -lcrypto
# v5qos owns the queue disciplines (ADR-0031, capability row 39): the document
# is v5.qos.v1, the encoder is tc, and the verdict is the kernel's own read-back.
# Its core is separate from the cadence so the host test judges every document
# and every tc answer without a device.
build v5qos "$ROOT/src/v5qos/qos_core.c" "$ROOT/src/v5qos/v5qos.c"
# v5statsd is the statistics reader (ADR-0035 phase 2): it samples the kernel's
# byte counters - the egress interfaces' and the per-client ones the nft sets
# keep - folds them into hourly history and answers the GUI's one query. Its
# core is separate so the host test judges the arithmetic (deltas, resets, hour
# folding, top-N grouping, the query document) without a device.
build v5statsd "$ROOT/src/v5statsd/stats_core.c" "$ROOT/src/v5statsd/v5statsd.c"
# v5keyd reads the Reset key and asks v5reset for the defaults (ADR-0043);
# its gesture is a pure core so the host test judges every shape of a press.
build v5keyd "$ROOT/src/lg6151m-keyd/key_core.c" "$ROOT/src/lg6151m-keyd/lg6151m-keyd.c"
# v5wdog feeds /dev/watchdog (mtk-wdt) while v5super, v5netd and SSH are live.
build v5wdog "$ROOT/src/v5wdog/wdog_core.c" "$ROOT/src/v5wdog/v5wdog.c"
# v5fan is the fan's only writer: the ladder (fan_core) against soc_max, a
# duty read back every pass, the boot speed back on a clean stop.
build v5fan "$ROOT/src/lg6151m-fan/fan_core.c" "$ROOT/src/lg6151m-fan/lg6151m-fan.c"
wait_all

for bin in v5state v5logd v5super v5health v5cfg v5ctl v5disk v5led v5hwmon v5timed v5fw v5sha256 v5webd v5qos v5statsd v5keyd v5wdog v5fan; do
    if ! file "$OUT/$bin" | grep -q 'ARM aarch64'; then
        echo "not an aarch64 binary: $OUT/$bin" >&2
        exit 1
    fi
    # The pinned musl-cross toolchain emits static-pie by default; both
    # "statically linked" and "static-pie linked" are loader-independent.
    if ! file "$OUT/$bin" | grep -Eq 'statically linked|static-pie linked'; then
        echo "not statically linked: $OUT/$bin" >&2
        exit 1
    fi
done
sha256sum "$OUT/v5state" "$OUT/v5logd" "$OUT/v5super" "$OUT/v5health" "$OUT/v5cfg" "$OUT/v5ctl" \
    "$OUT/v5disk" "$OUT/v5led" "$OUT/v5hwmon" "$OUT/v5timed" "$OUT/v5fw" "$OUT/v5sha256" \
    "$OUT/v5webd" "$OUT/v5qos" "$OUT/v5statsd" "$OUT/v5keyd" "$OUT/v5wdog" "$OUT/v5fan"
