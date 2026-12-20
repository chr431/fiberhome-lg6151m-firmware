# Platform C Daemons and Libraries

C11 sources for the LG6151M V6 platform daemons and shared libraries. No vendor
source or generated binaries live here.

## Host build and verification

```sh
make -C src HARDEN=1      # Build & link all 8 shipped V6 daemons (PIE/RELRO/canary/FORTIFY)
make -C src SANITIZE=1    # Build with ASan + UBSan
```

OpenWrt packaging lives under `openwrt/feed/lg6151m-hw/` and
`openwrt/feed/lg6151m-modem/` (both inherit `$(TARGET_CFLAGS)` and
`$(TARGET_LDFLAGS)` and link with `-DLG_SINK_V6 -Wall -Wextra -Werror`).
See [docs/architecture.md](../docs/architecture.md) for daemon boundaries.
