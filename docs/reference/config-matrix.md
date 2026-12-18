# Kernel and Build Config Matrix

## 1. V6 Kernel Profile (`field`)

V6 builds a single `field` kernel profile on Linux `6.18.44` from three
strictly non-overlapping fragments under `openwrt/target/`, synthesized
deterministically by `tools/build/v6_kernel_config.py` and audited against
the built `.config` by `tools/build/v6_image_audit.py --kernel-profile`
([ADR-0065](../adr/0065-v6-kernel-profile.md)):

| Area | V6 Source & Policy |
|---|---|
| SoC & platform (`00` base) | `openwrt/target/config-6.18-mt6990.fragment`: MT6990/T830 clocks, pinctrl, SPMI, PCIe Gen3, SGMII/ethernet, CCCI/ECCCI/CCMNI/DPMAIF modem stack, Cortex-A55 r2p0 errata (`1024718`, `1530923`, `2441007`), `PSTORE_RAM`, thermal/pwm-fan/watchdog |
| Board peripherals | `openwrt/target/config-6.18-lg6151m.fragment`: SPMI MTK PMIF, GPIO LEDs, USB MTU3 gadget, Type-C (`HD3SS3220`), `gpio-keys` (`CONFIG_INPUT_EVDEV`, `CONFIG_KEYBOARD_GPIO`) |
| Security hardening | `openwrt/target/config-6.18-hardening.fragment`: `STACKPROTECTOR_STRONG`, `FORTIFY_SOURCE`, `STRICT_KERNEL_RWX`, `STRICT_MODULE_RWX`, `RANDOMIZE_BASE`, `RANDOMIZE_KSTACK_OFFSET`, `SLAB_FREELIST_RANDOM`, `SLAB_FREELIST_HARDENED`, `SHUFFLE_PAGE_ALLOCATOR`, `INIT_ON_ALLOC_DEFAULT_ON`, `BUG_ON_DATA_CORRUPTION`, `SECURITY_DMESG_RESTRICT`, `DEBUG_WX`, `SLUB_DEBUG`; `DEVMEM`, `KGDB`, `KEXEC`, `KEXEC_FILE`, `PAGE_OWNER` disabled |
| WiFi | `mt76` / `mt7996e` built from pinned OpenWrt packages against `6.18.44` with stability/calibration patches (`openwrt/target/mt76/patches/`) |
| OpenWrt `CONFIG_KERNEL_*` bridge | `openwrt/configs/lg6151m-v6.defconfig` declares target/packages only (zero `CONFIG_KERNEL_*` lines); `tools/build/v6_kernel_config.py sync-openwrt` propagates fragment symbols controlled by OpenWrt `Config-*.in` into `.config`, refuses any silent override, and rejects stale diagnostic `.config` flags (`KASAN`/`DEBUG_VM`/`SLUB_DEBUG_ON`/`DMA_API_DEBUG`) when `--diag-fragment` is omitted |
| Boot cmdline | Bootloader (LK) + `chosen/bootargs` in `board/lg6151m/mt6990-fiberhome-lg6151m.dts` + Android boot v2 header `configs/boot/lg6151m-boot-v2.json`; `# CONFIG_CMDLINE_OVERRIDE is not set` |
| Temporary diagnostics | Isolated via `v6_build_fast.sh --diag-fragment <file>` / `v6_prepare_tree.sh --diag-fragment <file>` (`_local/`), never baked into the tracked fragments |

No `CONFIG_*` kernel switch may be edited directly in a prepared OpenWrt tree:
`v6_prepare_tree.sh --verify` checks byte-for-byte identity of the synthesized
`target/linux/mediatek/mt6990/config-6.18` and fail-closed conformance of `.config`.

For the frozen V5 baseline profile (and legacy BusyBox/image-budget provenance),
see branch `release/5.0` ([ADR-0041](../adr/0041-g18-one-field-profile.md),
[ADR-0063](../adr/0063-generation-model-by-reference.md)).
