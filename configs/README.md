# Configuration Directory

In `main` (V6 OpenWrt), this directory holds boot image layout metadata in
[`boot/lg6151m-boot-v2.json`](boot/lg6151m-boot-v2.json).

All V6 kernel config fragments are tracked as three non-overlapping files under
`openwrt/target/` (`config-6.18-mt6990.fragment`, `config-6.18-lg6151m.fragment`,
`config-6.18-hardening.fragment`) and synthesized fail-closed by
[`tools/build/v6_kernel_config.py`](../tools/build/v6_kernel_config.py)
([ADR-0065](../docs/adr/0065-v6-kernel-profile.md)). Legacy V5 kernel and
BusyBox fragments live on the frozen `release/5.0` branch.
