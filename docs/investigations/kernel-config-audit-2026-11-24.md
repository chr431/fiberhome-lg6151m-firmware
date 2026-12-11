# The kernel cannot be rebuilt from what is tracked: the 2026-11-24 config audit

> **Verdict.** "A kernel feature was not enabled, or a dependency was not compiled
> in" is not bad luck: it is a property of the tracked chain. Three gaps let it
> recur - nothing checks the *resolved* config, nothing checks that the tracked
> sources and the device tree are the ones the box was built from, and the
> kmod-shaped layer of a gateway kernel was never decided. One additive rebuild
> closes the class and is cheap (measured **+0.45 MiB** gzip in a 32 MiB p25),
> but it must not happen before the second gap is closed: built from the tree the
> build directory names today, the kernel silently loses the USB, 5G-downlink,
> modem-RF and I2C fixes, and the device tree loses the command line boot-g16 was
> flashed with.

## 1. Question

Five rounds in a row (2026-11-16 to 11-20) paid a p25 rebuild for one or two
missing kernel options. What does the class consist of today, which of its
instances are still open, what would a single rebuild have to contain to end it,
and can that rebuild be produced, and proved, from what this repository tracks?

## 2. Method

Host-side only; no device was contacted and no partition was written.

- The kernel the box runs: `scripts/extract-ikconfig` on `boot-g17` (slot A) and
  on the update kernel the last four bundles carry; both compared with the
  `.config` of the build directory that produced them.
- The tracked configuration: `configs/kernel/base-6.18.44.config` plus the dev
  and prod profiles, resolved with `make O=<scratch> olddefconfig` against the
  patched Linux 6.18.44 tree, then compared symbol by symbol with the on-box
  configs and with the Kconfig universe (`allyes`, `allmod`, `alldef`).
- The reference for what a gateway kernel on this SoC normally carries: the
  OpenWrt fork's `target/linux/generic/config-6.18`, its `mt6990/config-6.18`
  and its `package/kernel/linux/modules/*.mk` (1035 kmod definitions).
- The device tree: the tracked DTS plus the three patches that touch it,
  compiled with the tree's own `dtc`, decompiled and diffed node by node against
  the DTB on the box.
- The driver sources: base tree against the tree the on-box objects were
  compiled in, per file, plus `patch --dry-run` of every tracked patch.
- The candidate config: merged onto the dev profile, `olddefconfig` (every
  request must survive), then a full `Image` build with the same compiler as
  the on-box kernel, whose size is the p25 cost.

## 3. What the box runs

| fact | value | how it was read |
|---|---|---|
| slot A kernel | `boot-g17`, 6.18.44-v5 **#32** (`flash-state.tsv` still says #31) | IKCONFIG in the boot image |
| its profile | the tracked **dev** profile; the only difference is `ARM64_MTE` and what it selects | symbol-by-symbol diff |
| the update kernel (phase 2 of the chain) | the tracked **prod** profile plus an initramfs, in every bundle since alpha.35 | IKCONFIG of `boot-update-img` in the four bundles |
| the prod profile itself | not a clean production config: `KGDB`/`KDB`, `KEXEC`, `PAGE_OWNER`, `FUNCTION_TRACER`, `KPROBES`, `PERF_EVENTS` are on in both profiles; prod only drops debug info, dynamic debug and pstore, and adds the stack protector, init-on-alloc and the allocator hardening | diff of the resolved profiles |
| fragment requests that never reach the kernel | 11 of 175 (`NFT_FIB`, `NFT_FIB_INET`, `NFT_COUNTER`, `NFT_SET_HASH`, `NFT_SET_RBTREE`, `NFT_DUP`, `NETFILTER_XT_MATCH_CONNTRACK`, `MT76_PCI`, `USB_NET_CDCETHER`, `USB_NET_CDC_NCM`, `USB_NET_RNDIS_HOST`) | resolved-config survival check |
| of those, a real miss | `NFT_FIB`: in 6.18 the symbol has no prompt and is selected by `NFT_FIB_IPV4`/`NFT_FIB_IPV6`; `p1check` requires it, the kernel does not have it | tree Kconfig + resolved config |
| of those, a contradiction | `NETFILTER_XT_MATCH_CONNTRACK` needs `NETFILTER_XTABLES`, which the fragment deliberately leaves off | same |
| built but inert | `NFT_LOG` has no logger (`NF_LOG_SYSLOG` off, `nf_log_packet()` returns), `PSTORE` has no ramoops region in today's DTB (an earlier generation did have one, and it overflowed: `pstore: backend (ramoops) writing error (-28)` is ENOSPC, [ccci-rpcd-fsd](ccci-rpcd-fsd.md)), `FW_LOADER_USER_HELPER_FALLBACK` makes a missing firmware wait 60 s per file | tree source, decompiled DTB |
| needed by the device tree, not built | the `RESTORE_KEY`/`WPS_KEY` buttons (`KEYBOARD_GPIO` off), and the 95 C passive trips (`CPU_FREQ_THERMAL`/`DEVFREQ_THERMAL` off - only the fans can be driven) | `board/lg6151m/...dts`, resolved config |
| needed by an open incident, not built | `DETECT_HUNG_TASK`, `SOFTLOCKUP_DETECTOR`, `HARDLOCKUP_DETECTOR`, `WQ_WATCHDOG`, `PSI`, `MAGIC_SYSRQ_SERIAL` | 2026-11-23 wedge, below |

`docs/runbooks/lk-raw-shell.md` said the base config "keeps the symbol"
(`MAGIC_SYSRQ_SERIAL`); `configs/kernel/base-6.18.44.config` line 5394 says
`# CONFIG_MAGIC_SYSRQ_SERIAL is not set`, and so does the kernel on the box. The
serial-BREAK SysRq path that runbook describes therefore cannot work on slot A;
it was corrected in the same change as this page.

## 4. The record: sixteen rebuilds, fifteen of them three options or fewer

Sixteen p25 rebuilds after the first boot were triggered by this class; every
one changed at most two tracked patches, and fifteen changed at most three
Kconfig options. The table is the history; the rows after it are the instances
that left a mark and are not rebuilds.

| gen | date | what the generation changed | why | owner |
|---|---|---|---|---|
| G1 | 11-10 | DTB only: PHY nodes at 5/7 as `sgmii`, `fixed-link` dropped, plus lab-tree PCS and analog-table edits that are in no patch | eth1 had no carrier: the DTS asked for 2500base-x and nothing programmed the PCS | [dsa-an8855](dsa-an8855.md) |
| G2 | 11-11 | patches 0003, 0004; fragment gains `SPMI=m`, `SPMI_MTK_PMIF=m` | the radio never started (`+CSQ 99,99`); every downlink frame dropped | [p5-modem](p5-modem.md), [wan-downlink-stall](wan-downlink-stall.md) |
| G3 | 11-11 | patch 0005; `gmac0` `in-band-status` | the 1G port linked with no traffic | [eth-1g-port-open](eth-1g-port-open.md) |
| G4 | 11-11 | patch 0006 | the downlink stalled after ~5.7k packets | [wan-downlink-stall](wan-downlink-stall.md) |
| G5 | 11-14 | patch 0007 | a modem stop spun to a hang-detector panic | [ccci-rpcd-fsd](ccci-rpcd-fsd.md) |
| G6 | 11-16 | 7 options: `USB_MTU3(_GADGET)`, `TYPEC`, `TYPEC_HD3SS3220`, `EXTCON`, `USB_ROLE_SWITCH`; patch 0008 | no UDC, and no I2C adapter at all | [usb-capability](usb-capability.md) |
| G7 | 11-16 | DTB only: `connector` child for the hd3ss3220 node | probe returned `-ENODEV` | same |
| G8 | 11-16 | drops `USB_MTU3_DUAL_ROLE`, patches 0009, 0010 | device mode was never programmed in a gadget-only build | same |
| G9, G10 | 11-16 | 0009 v2, then 0011 | UDC stayed "not attached" | same |
| G11 | 11-16 | 0009 v3 | first cold-boot enumeration | same |
| G12 | 11-17 | `CONFIG_LEDS_GPIO=y` and patch 0012 | the front panel was dark | [hw-surface-bringup](hw-surface-bringup.md) |
| G13 | 11-18 | DTB only: `loglevel=8 ignore_loglevel` to `loglevel=4` | the driver's console spam overran the UART and blocked serial recovery | `flash-state.tsv` |
| G14 | 11-20 | `CONFIG_CRYPTO_USER_API_HASH=y` | `v5sha256` exited 3; the chain hashed at 2 MB/s | [ADR-0025](../adr/0025-update-chain.md) |
| G15 | 11-20 | `NET_SCH_INGRESS`, `NET_CLS_MATCHALL`, `IFB` (and selected `NET_REDIRECT`) | the aggregate shaping stage could not be built | [ADR-0031](../archive/adr/0031-egress-shaping.md) |

### 4.1 Instances that are not rebuilds

- **Option-only or patch-only work that was worked around instead of fixed:**
  `CONFIG_SPMI` off (patch 0002, then hand-loaded modules - no VLP clock provider
  exists, [hardware-driver-gaps](../archive/reference/hardware-driver-gaps.md));
  `CONFIG_CFG80211_WEXT` off, so the vendor `iwconfig`/`iwpriv` are useless
  ([p4-wifi](p4-wifi.md)); `CONFIG_HW_NAT=y` with no module that installs the
  hook (patches 0004/0006 only keep the ring from stalling).
- **Interface that does not exist on this kernel:** `/dev/ccci_md_log`
  ([ccci-rpcd-fsd](ccci-rpcd-fsd.md)); `/dev/ccci_ipc_5`
  ([ccci-mdinit-behaviour](ccci-mdinit-behaviour.md)); `/dev/block/md*` (built by
  hand from the GPT map); `spm_is_md1_sleep()` a stub
  ([hardware-driver-gaps](../archive/reference/hardware-driver-gaps.md)); the USB
  regulator providers (vusb33, vbus, LDO27) register nothing, so `mtu3` probes on
  a dummy regulator and relies on the boot firmware
  ([usb-capability](usb-capability.md)); the update kernel has no clock (no RTC,
  no NTP), so its phase-2 files are dated 1970 and the mtime-ordered trim eats
  them first - worked around with a staged timestamp
  (`flash-state.tsv`, the alpha.32 row).
- **Config drift that cost a boot or a session:** an ethernet flight built with
  the in-tree `.config` (127 options off, every process died with SIGSEGV,
  [p1-build](../archive/runbooks/p1-build.md)); an ethernet flight built with the
  instrument profile (the lab initramfs kills every program for 1800 s, same
  page); `root=` in no tracked file, so a rebuild from the tracked DTS produced a
  kernel that could not mount its rootfs ([ADR-0023](../adr/0023-board-dts-in-git.md)).
- **The module ABI unit:** a p25 rebuilt while p26 kept the previous five WiFi
  modules, and with `CONFIG_MODVERSIONS` off nothing said so; the radio was dead
  for six boots ([wifi-radio-dead-2026-11-20](wifi-radio-dead-2026-11-20.md)).
- **A default that hid a death:** the kernel logs a fatal signal only with
  `kernel.print-fatal-signals`, which was 0, so the 11-23 wedge could not say what
  killed each SSH child; the network model now sets it (its one non-net key,
  [wedge-2026-11-23](wedge-2026-11-23.md)).
- **Adjacent, userspace build options that show the same shape:** `nft` built
  without JSON, `wget` with no `/etc/services`, BusyBox's `wget` spawning an
  `openssl` the image did not carry, `hostapd` without SAE/EC.
- **Four module-only rebuilds that never wrote p25** (mtu3, mt7996e with patch
  0001, two PMIC peek modules, the five-module set).

### 4.2 Still open, and caused by something not built

`HW_NAT`/PPE offload; `spm_is_md1_sleep` stub; `/dev/ccci_md_log`; the MT6685 RTC
driver; the MT6361 regulator; PHY reset GPIOs 51/53 absent from the DT; SIM
hot-plug with no driver; WiFi/modem RF coexistence; the mt76 LED `list_add`
warning; the RTNL holder of the 10:36 wedge, which no current facility names
([wedge-2026-11-23](wedge-2026-11-23.md)); per-client shaping (no classifier);
the conntrack table unreadable from
userspace (`NF_CT_NETLINK`, `NF_CONNTRACK_PROCFS`, `NF_CONNTRACK_MARK` - blocked
on for the statistics reader, [project-state](../reference/project-state.md));
the userspace conntrack mark the egress document wants
([ADR-0032](../archive/adr/0032-egress-cellular-and-radio-control.md)); module signature
enforcement (deferred to a P6.4 that has shipped).

## 5. Three places where the tracked chain was not the box

Sections 5.1 and 5.2 were closed the same day this audit was written, as the
"Step 0" it asks for: the twelve C files are now reproducible from
`patches/kernel/` alone and the DT rebuilds byte-identically. Section 5.3 is
still open. Each subsection keeps what was found and records the proof.

### 5.1 The driver sources

`tools/build/kernel_build.sh` takes `--src` and `image_build.py` calls it with
`--kernel-src`; the runbook's example names `/root/v5-kernel`
([image-build](../runbooks/image-build.md)). That tree carries **none** of the
C-side changes of `patches/kernel/*.patch`: it differs from the full tree the
on-box kernel was built from (`/root/lab-kernel/linux-6.18.44`) in exactly the
twelve files the patches target. The build directory `/root/v5-kernel-g15` is now
an `O=` directory whose `source` link points at `/root/v5-kernel`; the g17
objects in it were compiled in-tree (DWARF: relative file names, `comp_dir`
`/root/v5-kernel-g15`) from a full tree that no longer exists there. Its
`i2c-mt65xx.o` carries `mediatek,mt6990-i2c`; an object built from
`/root/v5-kernel` today does not.

What "base plus tracked patches" reproduces, per file:

| file | patch | result |
|---|---|---|
| `spmi-mtk-pmif.c` | 0002 | identical, **but only with `-p4`** - the patch header is absolute, `-p1` (the runbook's recipe) finds no file |
| `port_rpc.c` | 0003 | identical, same `-p4` |
| `ccci_hif_dpmaif.c` | 0004 + 0006 | identical (0004 `-p4`, 0006 `-p1`) |
| `ccci_vendor_compat_stubs.c`, `modem_sys1.c` | 0007 | identical |
| `mtu3.h` | 0009 | identical (that hunk) |
| `i2c-mt65xx.c` | 0008 | **not reproducible**: `patch: **** malformed patch at line 34` (rc 2) - the file cannot be applied at all |
| `pcs-mtk-lynxi.c` | 0005 | **not reproducible**: hunks 1, 2, 4, 5 fail on the base file |
| `mtu3_core.c`, `mtu3_dr.c` | 0009 | **not reproducible**: a hunk fails; `mtu3_dr.c` reads as previously applied |
| `phy-mtk-xsphy.c` | 0011 | **not reproducible**: 3 lines differ beyond the tracked patch |
| `phy-mtk-mt6990-sgmii.c` | none | **not reproducible**: 665 lines, no patch describes them |

**Closed the same day.** The series was rebuilt from the as-built tree and now
applies with plain `-p1` and no fuzz: 0002-0004 carry `a/`/`b/` headers, 0008's
hunk counts match its body, 0005/0009/0011 were re-cut, and 0013 is new - the
MT6990 SGMII gen1/gen2 selection, the change that had no patch (its as-built
file is CRLF; the patch carries LF and the object it compiles to is the same).
Base plus the whole series reproduces all twelve files byte for byte, and a full
build from it reproduces p25's `Image` except two build-id notes
((local workstation capture)). A host test,
[test_kernel_patches.py](../../tests/unit/test_kernel_patches.py), now fails on
three of the four defects this table found - absolute headers, a timestamped
header, CRLF, a hunk whose `@@` counts do not match; it cannot see the fourth,
a hunk that no longer matches the source.

### 5.2 The device tree

The tracked DTS plus patches 0005/0010/0012 composed to
`0d7b0a45...`, the hash `tests/unit/test_board_dts.py` pinned as the file
boot-g15 was built from. Compiled, that DTB and the DTB on the box differed in
**one line**: `chosen/bootargs`. The tracked file said
`loglevel=8 ignore_loglevel`; the box said `loglevel=4`. G13 made that edit with
an untracked `sed` on the then-tree
(`_local/work/agent/build-g16-dtb.sh`), and it never reached git. Both command
lines carry `kgdboc=ttyS0,921600`, `page_owner=on`, `initcall_debug`,
`earlycon` and `panic=10`: every boot of the V5 kernel has had the kernel
debugger attached to the operator's serial console.

**Closed the same day.** The tracked base carries `loglevel=4` now; composed
with the three patches and compiled with the kernel's own `dtc` it is
**byte-identical** to the `boot-g17.dtb` on p25 (120,893 B, `85ef1571...`), not
merely equal everywhere else. The oracle moved to `5c2c44f6...`, the pin to
`39864ebf...` ([ADR-0023](../adr/0023-board-dts-in-git.md)).

### 5.3 The config of the two kernels in a bundle

Slot A runs the dev profile; the update kernel is the prod profile. ADR-0025 and
[config-matrix](../reference/config-matrix.md) describe one config plus an
initramfs. The difference is small (11 symbols: the initramfs lines and three
traffic-control symbols added after the update kernel was built) but it means
"the update kernel is the running kernel plus an initramfs" has not been true
since 11-20, and the sentence in `config-matrix.md` that the prod chain "has
never shipped a kernel" was wrong - it has shipped, as the phase-2 kernel of
every bundle. Both are corrected in the same change as this page.

Also incomplete for a rebuild: `tools/build/wifi_module_build.py` builds three of
the five modules the overlay pins; `cfg80211.ko` and `mac80211.ko` are produced by
hand. And `tools/build/kernel_build.sh` does not pass the `HOSTCFLAGS` shim
`docs/archive/runbooks/p1-build.md` section 2.1 says every build on this tree needs - the current tree
compiles `modpost` without it, so that section has aged; the script and the
runbook disagree either way.

## 6. Why it recurs

1. **Nothing judges the resolved config.** `config_merge.py --verify` checks the
   merged *text* against the request; `p1check` checks the same text. A request
   whose dependency is missing, or whose symbol no longer exists, disappears at
   `olddefconfig` and every gate stays green - eleven lines are in that state
   today, and `p1check` asserts one of them as required.
2. **Nothing judged "tracked source equals built source".** Patches that did not
   apply, an edit made in the compiled DTB, a build directory that pointed at an
   unpatched tree: none of it failed a gate, and each costs a boot when it
   surfaces. Since 2026-11-24 a host test parses the series
   ([test_kernel_patches.py](../../tests/unit/test_kernel_patches.py)) and the
   corpus is proved once against the box; a gate that would run that proof on
   every build does not exist yet (section 10).
3. **The kmod layer was never decided.** The base config is OpenWrt's built-in
   baseline; of 1035 kmod definitions in the fork, 92 are fully covered, 61
   partly, 882 not at all - including the conntrack helpers, flow offload, most
   qdiscs and classifiers, IPsec and the tunnels. OpenWrt ships those as packages;
   an image with no package system has to decide, once, what it carries.
4. **Each generation fixed the symptom.** Sixteen rebuilds, fifteen of them three
   options or fewer.

## 7. The one rebuild: scope and measured cost

The candidate is one profile change against the dev baseline, purely additive:
**122 symbols requested, 122 survive `olddefconfig`**; against the on-box kernel
160 symbols go off-to-on and exactly one goes on-to-off (the firmware-loader
fallback, on purpose). Nothing that is on today turns off. The scope is grouped
by what it serves; every symbol was checked against this tree's Kconfig, not
against memory.

- **A. Fix what is requested but absent.** `NFT_FIB_IPV4`, `NFT_FIB_IPV6`,
  `NFT_FIB_INET` replace the no-op `NFT_FIB=y`; drop the nine stale lines
  (counters, set types and `dup` are built into `nf_tables` in 6.18; `MT76_PCI`
  and the three host-side `USB_NET_*` no longer exist or have no dependency).
- **B. The kernel's own evidence for the next wedge.** `DETECT_HUNG_TASK`,
  `SOFTLOCKUP_DETECTOR`, `HARDLOCKUP_DETECTOR` (the tree picks the buddy
  implementation), `WQ_WATCHDOG`, `MAGIC_SYSRQ_SERIAL`, `PSI` with
  `PSI_DEFAULT_DISABLED`, `NETCONSOLE` + `NETCONSOLE_DYNAMIC`, `PROC_CHILDREN`.
  The first four log on their own; the rest are inert until used.
- **C. What a gateway needs that OpenWrt ships as kmods.** nftables:
  `NF_LOG_SYSLOG`, `NF_TABLES_ARP`, `NF_TABLES_BRIDGE`, `NFT_BRIDGE_META`,
  `NFT_BRIDGE_REJECT`, `NFT_CONNLIMIT`, `NFT_SOCKET`, `NFT_TPROXY`,
  `NFT_SYNPROXY`, `NFT_NUMGEN`, `NFT_HASH`, `NFT_TUNNEL`, `NFT_OSF`,
  `NFT_DUP_IPV4`, `NFT_DUP_IPV6`, `NFT_DUP_NETDEV`, `NFT_FWD_NETDEV`,
  `NFT_REJECT_NETDEV`, `NFT_QUEUE`, `NFT_FLOW_OFFLOAD`, `NF_FLOW_TABLE` (+INET,
  PROCFS), the two `NETFILTER_NETLINK_*` backends. Conntrack:
  `NF_CONNTRACK_PROCFS`, `_TIMEOUT`, `_EVENTS`, `_MARK`, `NF_CT_PROTO_GRE`,
  `NF_CT_NETLINK` (+`_TIMEOUT`), the FTP/TFTP/SIP/PPTP/H323/IRC helpers.
  Traffic control: `CAKE`, `CODEL`, `FQ`, `TBF`, `PRIO`, `SFQ`, `DRR`, `ETS`,
  `PIE`, `FQ_PIE`, `HHF`, `DUALPI2`, `HFSC`, `NETEM`; classifiers `U32`, `FW`,
  `FLOWER`, `BASIC`, `FLOW`, `ROUTE4`, `BPF`; `EMATCH` with `U32`, `CMP`,
  `NBYTE`, `META`; actions `PEDIT`, `POLICE`, `CSUM`, `VLAN`, `SKBEDIT`,
  `SKBMOD`, `NAT`, `CONNMARK`, `BPF`. Links and diagnostics: `NET_IPIP`,
  `NET_IPGRE` (+DEMUX), `IPV6_SIT`, `IPV6_TUNNEL`, `PPP_FILTER`,
  `PPP_MULTILINK`, `TCP_CONG_BBR`, `INET_DIAG_DESTROY`, `PACKET_DIAG`,
  `UNIX_DIAG`, `NETLINK_DIAG`.
- **D. Board and image.** `INPUT_EVDEV`, `INPUT_KEYBOARD`, `KEYBOARD_GPIO` (the
  two buttons the DT declares), `CPU_FREQ_THERMAL`, `DEVFREQ_THERMAL` (what the
  DT's 95 C trips would act on), `FW_LOADER_USER_HELPER_FALLBACK` off, the
  `LEDS_TRIGGER_PANIC`/`TRANSIENT`/`ONESHOT`/`ACTIVITY` set, `SQUASHFS_ZSTD`,
  `SQUASHFS_LZ4`, `SQUASHFS_ZLIB`, `SQUASHFS_4K_DEVBLK_SIZE`, `SQUASHFS_XATTR`,
  `RD_LZ4`, `CGROUP_PIDS`, `CGROUP_FREEZER`, `CGROUP_DEVICE`, `MEMCG`,
  `CRYPTO_USER_API_SKCIPHER`, `_AEAD`, `_RNG`.

**Measured cost** (same tree, same compiler as the on-box kernel): Image
24,682,504 -> 25,794,568 bytes (**+1.06 MiB**); gzip -9 9,042,092 -> 9,509,050
(**+0.45 MiB**). p25 is 32 MiB and the boot image is 9.16 MB, so the whole set
costs about 15 % of the partition's headroom.

**Not included, validated separately (46 symbols, all resolvable):** IPsec, L2TP
and PPTP (capability row 100 refuses the VPN server), VXLAN/GENEVE/MACSEC/
bonding/team, the heavier tracers and `DEBUG_LIST` (dev-profile material),
`SCHEDSTATS`/`TASKSTATS`/`TASK_DELAY_ACCT`, `MAC80211_HWSIM`, and the
`PANIC_ON_OOPS`/`BOOTPARAM_*_PANIC` family, whose enabling is a policy.

## 8. What no config can fix

Hardware NAT/PPE offload, `spm_is_md1_sleep()`, `/dev/ccci_md_log`,
`CONFIG_MTK_ECCI_NO_MDINIT` (it is only selectable with data-plane type 2, and
V5 runs type 3 - the kernel's process-name gate can only be removed by a patch),
the MT6685 RTC and MFD, the MT6361 regulator, the PHY reset GPIOs, SIM hot-plug,
RF coexistence. `CPU_IDLE` off and the `userspace` cpufreq governor are not gaps
but unset policies; they are left out of this round on purpose.

## 9. What the rebuild needs decided

1. **Order.** The rebuild should wait for section 5 to be closed - regenerating
   the twelve source changes and the bootargs into tracked files, and proving by
   object comparison that a rebuild reproduces the box. Rebuilding first is how
   the 5G downlink and the USB port would silently go away. **Done 2026-11-24**
   for 5.1 and 5.2: the series applies with `-p1`, the DT is byte-identical and
   the Image differs only in its two build-id notes
   ((local workstation capture)).
2. **Profile.** Keep the dev-based profile for this generation (the delta is then
   purely additive) and take the prod hardening as its own generation, soaked on
   its own: the stack protector and init-on-alloc change the codegen of every
   vendor-adjacent driver. The prod profile as it stands also carries `KGDB`,
   `KEXEC` and `PAGE_OWNER`; those belong in none of the two.
3. **The lab leftovers.** Remove `KGDB`/`KGDB_KDB`/`KGDB_SERIAL_CONSOLE`,
   `KEXEC`/`KEXEC_FILE`, `PAGE_OWNER` and the bootargs that arm them
   (`kgdboc=`, `page_owner=on`, `initcall_debug`); keep `FRAME_POINTER`, which is
   what makes the D-state stacks readable. The symbols went with the field
   profile on 2026-11-24; the bootargs wait for the DT round.
4. **The three behaviour changes.** The CPU/GPU throttling is what the device
   tree already asks for. The hung-task and lockup reports only log. The SysRq
   mask (`kernel.sysrq`) is a userspace decision and stays at `0x1`; the build
   only has to make the path exist.

## 10. Open items

- Decisions 2-4 of section 9; then the generation itself, host-side until the
  signing step. Step 0 (section 9 item 1) landed on 2026-11-24.
- One of the two gate defects this audit earns is in place: the host test that
  parses every patch ([test_kernel_patches.py](../../tests/unit/test_kernel_patches.py)),
  and so is the other: `kernel_build.sh` now runs
  [config_resolved.py](../../tools/build/config_resolved.py) between
  `olddefconfig` and the build, and the field profile is 312/312
  ((local workstation capture)). On the retired dev profile
  the gate fails with exactly the eleven symbols this audit counted - the check
  is calibrated against the defect it exists for.
- `flash-state.tsv` says `#31`; the image says `#32`.
- Unread by this audit: `docs/investigations/ccci-rpcd-fsd.md` past its hit
  windows, and the runbooks not named here. The historical rows rest on the
  documents they cite; the g14-g17 rows, the three sections of 5 and the numbers
  in 3 and 7 were re-measured here.

## 11. Evidence, and one incident during the audit

(local workstation capture) holds the extracted configs,
the diffs, the OpenWrt reference tables, the DTB comparison, the per-file patch
state, both size builds and `README.md`, which indexes them.
(local workstation capture) holds the Step 0 closure:
the four scripts that regenerate the series, compose and compile the DT, apply
the series to a pristine tree and build the Image, with their logs and hashes.

One incident: the first size-measurement script copied `/root/v5-kernel-g15`
(an `O=` build directory whose generated `Makefile` exports
`KBUILD_OUTPUT=/root/v5-kernel-g15`) and ran `make mrproper` in the copy; the
clean ran in the original and removed about 7,890 generated files, and a later
`make -n` relinked `vmlinux.unstripped` (the link recipe begins with `+` and is
executed under `-n`). Everything was restored from the `cp -a` copy taken
seconds earlier and verified (file list, `Image` hash `01c09daa...`,
`vmlinux.unstripped` reproduces the untouched `vmlinux` and `Image` byte for
byte, `.version` set back to 32). The source trees, the repository and the device
were not touched. The audit scripts now always pass `O=` explicitly.
