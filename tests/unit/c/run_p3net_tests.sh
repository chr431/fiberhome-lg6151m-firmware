#!/bin/sh
# Compile and run the P3 network logic self-test with a Linux C compiler.
# Used by tests/unit/test_p3net.py on Linux and inside WSL on Windows.
set -eu

cd "$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)"
CC="${CC:-cc}"
OUT="${OUT:-/tmp/p3net_selftest}"

$CC -std=c11 -Wall -Wextra -Werror -O2 \
    -Isrc/common -Isrc/v5netd -Isrc/v5nft -Isrc/v5dhcp -Isrc/v5wan \
    tests/c/p3net_selftest.c \
    src/v5netd/netjson.c src/v5netd/netmodel.c src/v5netd/wanmode.c src/v5netd/eth_heal.c src/v5netd/nl.c src/v5netd/probe.c \
    src/v5nft/nftmodel.c src/v5dhcp/dhcpgen.c src/v5wan/wanplan.c \
    src/common/lg_util.c \
    -o "$OUT"

"$OUT"
