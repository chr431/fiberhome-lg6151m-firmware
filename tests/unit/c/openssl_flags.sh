#!/bin/sh
# openssl_flags.sh - where the OpenSSL the host tests link is, on this venue.
#
# The system's, as pkg-config names it (libssl-dev on Ubuntu). The tree's own
# sysroot (tools/build/openssl_build.sh) is the box's architecture's: the
# image's binaries link it, and a host test cannot. A venue with no OpenSSL
# cannot build what links it - v5uplink's broker, the test servers - and the
# ledger names that need (openssl).
#
# Sourced, not run. Sets SSL_CFLAGS and SSL_LIBS, and returns nonzero when
# there is no OpenSSL.
openssl_flags() {
    if command -v pkg-config > /dev/null 2>&1 && pkg-config openssl > /dev/null 2>&1; then
        SSL_CFLAGS=$(pkg-config --cflags openssl)
        SSL_LIBS=$(pkg-config --libs openssl)
        return 0
    fi
    return 1
}
