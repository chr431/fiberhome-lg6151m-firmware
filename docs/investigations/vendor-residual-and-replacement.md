# What vendor code is left, and what it costs to replace

## Question

After alpha.15 the WiFi stack and the 5G data path both work, but "works" is
not "source-built". Which vendor components are still on the two paths, which
of them can be replaced by code this repository owns, what does each
replacement cost, and what is the floor that no amount of source work can
remove?

## Method

1. Read-only inventory over SSH on the running alpha.15 image (files, modes,
   sizes, running processes, mounts) and of the staged quarantine under
   `/data/v5`, with the binaries copied to the host for static analysis.
2. Static ELF inspection of the quarantine binaries with `readelf` and
   `strings` (aarch64, never executed outside the device): dynamic dependency
   closure, device nodes, and the RPC/FS surface each one owns.
3. Kernel-side comparison: the CCCI driver in this repository is source
   (6.18.44 + [patches](../../patches/kernel/)), so the ioctl set, the port
   table and the RPC split between kernel and user space are readable facts,
   not vendor documentation.
4. One controlled boot experiment: the modem chain started **without**
   `ccci_rpcd_com`, to measure whether that daemon is on the critical path.
   The original chain was restored and the device verified afterwards.
5. Everything measured here is dated; the raw transcript is outside git in
   (local workstation capture).

## Evidence

### E1. The three tiers

| Tier | Meaning | Items | Source-buildable |
|---|---|---|---|
| A | closed firmware and calibration | modem `md1img`/`md1dsp` + five coprocessor images + `lk`/`tee`; the 13 `mt7992_*` WiFi firmware files; the per-board EEPROM/`/nvcfg/e2p` calibration | **no** |
| B | vendor userspace shipped **in the image** | `iw` + `libnl-tiny.so.1`; `regulatory.db` + `.p7s` | yes |
| C | vendor userspace on the **boot path**, staged under `/data/v5` | `ccci_mdinit`, `ccci_fsd`, `ccci_rpcd_com`, `nvram_daemon`, `mipc_wan_cli` + 14 libraries; the `p39` vendor rootfs mount | yes |

Tier A is the floor. No source tree in this project, and none upstream,
rebuilds the modem DSP, the WiFi MCU firmware or the bootloader; they are
hashed in [firmware.lock](../../firmware.lock) and stay outside git by
invariant 5. The WiFi firmware is not even vendor-specific: it is the official
linux-firmware release, redistributable, listed in
[p4-firmware-inventory.tsv](../../packages/p4-firmware-inventory.tsv).

### E2. What already is source-built

| Path | Component | Provenance |
|---|---|---|
| both | kernel 6.18.44-v5 | [sources.lock](../../sources.lock) + six tracked patches |
| WiFi | `mt7996e`, `mt76`, `mac80211` | kernel tree + [0001](../../patches/kernel/0001-mt76-mt7996-drop-global-beacon-gcd.patch), built by [wifi_module_build.py](../../tools/build/wifi_module_build.py) |
| WiFi | `hostapd` 2.12 | [sources.lock](../../sources.lock), static-pie, 5,248,752 B |
| LAN | `nft` 1.1.7, `udhcpd`, `dropbear`, BusyBox | source pins and [nftables_build.sh](../../tools/build/nftables_build.sh) |
| Modem | CCCI, CCMNI, DPMAIF, MIPC codec, `v5modemd` | kernel tree + [src/libmipc](../../src/libmipc) |

So "WiFi is source-built" is already true for everything except two userspace
files and the firmware. "Modem is source-built" is true for the kernel half
only; the bootstrap is vendor.

### E3. The quarantine, measured

Staged under `/data/v5/modem` on the device (never in git; hashes in the
evidence file):

| Binary | Bytes | Dynamic closure |
|---|---:|---|
| `ccci_mdinit` | 68,080 | libccci, libuci, libubox, libgcc_s, libc |
| `ccci_fsd` | 147,224 | libnvram, libfile_op, libubox, libgcc_s, libc |
| `ccci_rpcd_com` | 67,416 | libccci, libuci, libubox, libgcc_s, libc |
| `nvram_daemon` | 67,744 | libnvram, libfile_op, libubox, libgcc_s, libc |
| `mipc_wan_cli` | 134,544 | libmipc_msg, libjson-c, libuci, libubus, libql_at, libdtmf_detect, libasound, libubox, libgcc_s, libc |

Plus 14 libraries and a musl loader under `/data/v5/modem/lib`, and the
read-only `p39` vendor rootfs, which the bring-up script mounts to run the
vendor dial with **its** loader (`/mnt/p39/lib/ld-musl-aarch64.so.1`).

Where each one sits, from its own strings:

- `ccci_mdinit` — `/dev/ccci_ipc_5`, `/dev/ccci_monitor`, `/dev/devmap`,
  `/sys/kernel/ccci/{boot,lk_md,version}`, `/tmp/nvram_init`. It drives the
  MD boot through the CCCI ioctls and waits for the NVRAM flag.
- `ccci_fsd` — `/dev/ccci_fs` + `/mnt/vendor/{nvdata,protect_f,protect_s}`.
  It implements the modem file service: `FS_CCCI_Open/Read/Write/Seek/Close`,
  `FindFirst/FindNext`, `Rename`, `Delete`, `CreateDir`, `GetFileSize`.
- `ccci_rpcd_com` — `/dev/ccci_rpc`, `/dev/ccci_md1_sta`,
  `/dev/block/md1img`. It answers the RPC requests the kernel forwards to user
  space (below), including the DRDI control and the SAR table query.
- `nvram_daemon` — creates `/tmp/nvram_init` (observed: 1 byte, created at
  boot, process already gone by the time the modem is up). Its whole runtime
  footprint is that flag plus the NVRAM view mounts.
- `mipc_wan_cli` — the vendor dial client. Table driven; the only component
  that knows the data-call message ids.

### E4. Kernel and user space split the RPC work

The kernel's `port_rpc.c` answers these `op_id`s itself: GPIO number/attr/val,
ADC number/val, TDD EINT, EMI clock type, RF clock buffer, USIM2NFC, CCCI LHIF
mapping, DTSI query, card type, IT, and (flashless builds) SAR table index.

It forwards exactly four to user space, and this is the surface a replacement
daemon must implement:

| `op_id` | Owner today | What it is |
|---|---|---|
| `IPC_RPC_SAR_TABLE_IDX_QUERY_OP` | `ccci_rpcd_com` | SAR table index; the vendor daemon logs `mtk_sar_table_id_get fail` and still answers |
| `IPC_RPC_QUERY_AP_SYS_PROPERTY` | `ccci_rpcd_com` | AP system property query |
| `IPC_RPC_AMMS_DRDI_CONTROL` | `ccci_rpcd_com` | AMMS v3 DRDI control; the DRDI blob comes out of `/dev/block/md1img` |
| `RPC_CCCI_LGE_*` | only with `CONFIG_MTK_TC1_FEATURE` | not built here |

The DRDI **set index** is a different request, `IPC_RPC_DTSI_QUERY_OP`, and the
kernel answers it — that is what
[0003](../../patches/kernel/0003-ccci-drdi-rf-set-idx.patch) fixed when it made
the modem load RF set 12 instead of the sentinel.

### E5. Measured: `ccci_rpcd_com` is required, and not for boot

One controlled boot with the RPC daemon removed (`ccci_mdinit` and
`ccci_fsd` only):

| Moment | Observation |
|---|---|
| t=11 s | `md1:4` — the modem booted without the RPC daemon |
| t=17 s | `+CSQ: 20` — radio, SIM and registration fine |
| t=38 s | the vendor dial returned a bearer, `renamed ccmni1 -> wwan0`, ping OK |
| t=50 s | `md_state 3 -> 5`, `assert para0 = 0x00000001, para1 = 0x07fdae40` |
| t=109 s | second assert; final state `md1:5`, no `wwan0`, `Network unreachable` |

Control after restoring the chain and rebooting: `md1:4`, bearer up, ping 0%
loss, zero assert lines in dmesg.

So the RPC daemon is not needed to *reach* `md1:4`; it is needed for the MD to
**stay** there. That is the worst kind of dependency — it fails forty seconds
after a boot that looks healthy, which is exactly the shape of the previous
downlink defect. It also gives a replacement a precise oracle: boot, wait two
minutes, assert count must stay zero.

### E6. The dial is not the only thing standing on `p39`

The bring-up script runs the vendor client with the vendor loader and
libraries from the read-only `p39` rootfs. Removing `mipc_wan_cli` removes the
whole mount; nothing else in the V5 boot chain reads `p39`.

## Feasibility, item by item

Effort is calendar estimate for one engineer with the device on the bench,
including device iteration; it is not a commitment.

| # | Replace | With | Effort | Risk | Blocker / next test |
|---|---|---|---:|---|---|
| 1 | `iw` + `libnl-tiny` (Tier B) | `v5wifid`: nl80211 `NEW_INTERFACE`/`SET_INTERFACE`/`DEL_INTERFACE`, reusing [v5netd/nl.c](../../src/v5netd/nl.c) | 3-5 d | low | none; the only dependency is the second AP netdev, already proven |
| 2 | `nvram_daemon` | the existing [nvram_ready](../../src/lg6151m-modemd/nvram_ready.c) shim plus the four view mounts | 3-5 d | low | none; the process already exits at boot |
| 3 | `ccci_rpcd_com` | `v5rpcd`: the three `op_id`s of E4, DRDI blob read from `md1img` | 2-4 wk | medium-high | needs the AMMS/DRDI framing; E5 supplies the pass/fail oracle |
| 4 | `ccci_mdinit` | **done 2026-11-12**: `v5mdboot` sets the boot data, starts the MD, gates on the NVRAM marker, declares the image and owns `/dev/ccci_monitor` | done | medium | cold-boot proof pending; the kernel still gates `DO_START_MD` on `current->comm`, see [ccci-mdinit-behaviour](ccci-mdinit-behaviour.md) |
| 5 | `mipc_wan_cli` | `v5modemd --data-call` | 1-2 wk | medium | **the refusal is explained (2026-11-11)**: the modem requires a 0x0203 deactivate plus a 0x0303 commit before the act, the APN padded to its 100-byte field, and non-empty 0x8106/0x8107 fields carrying a fixed 64-byte template. With all four the modem answers with a bearer; see the evidence note |
| 6 | `ccci_fsd` | `v5mdfs`: FS protocol + NVRAM file backend | 4-8 wk | **high** | protocol recovery; this is the only genuinely large item |
| — | `regulatory.db` | `wireless-regdb` source, signed with a project key and a kernel cert | 2-4 d | low | low value: the current file is already an upstream signed artifact, so recording its provenance is the better fix |

Two hypotheses worth one device run each before item 6 is funded:

- **Port hypothesis.** Our dial sends `0x0201` from `/dev/ttyCMIPC5` (client
  name `wwan`); the vendor client uses `/dev/ttyCMIPC6`
  (`mipc_wan_cli`). If the modem validates the data-call client, that is the
  discriminator that "byte-identical frames" could never explain. Test: run
  `v5modemd --port mipc_wan_cli --query data-call` on a booted modem.
- **Order hypothesis.** The vendor sequence deactivates a stale context before
  dialling; our daemon may race it. Test: same run with an explicit
  `--data-call-deact` first.

If either passes, item 5 drops to days and takes the `p39` mount with it.

## Conclusion

- **The floor is firmware, not userspace.** After Tier B and Tier C are gone,
  what remains is the modem image, the WiFi firmware, the board calibration and
  the bootloader — all hash-pinned, none rebuildable from any source we have.
  "All source-built" in WiFi/modem therefore has to mean **zero vendor
  userspace**, with closed firmware as a declared, hashed exception.
- **WiFi is one week from that line**: two files in the image (`iw`,
  `libnl-tiny`) and a provenance row for `regulatory.db`.
- **Modem is 9-17 weeks**, and the order matters: `v5rpcd` and `v5mdboot` are
  bounded because the kernel half is ours and the RPC surface is three
  `op_id`s; `v5mdfs` is the one item with real discovery risk.
- **The cheapest high-value move is the dial**: it removes the `p39` mount and
  the largest dependency closure in the quarantine, and its codec is already
  written. Two device runs decide whether it is days or weeks.
- **Every `md1:5` is a reboot.** The modem makes experiments expensive, so a
  variant-boot harness (the one used for E5) should become a tracked tool
  before items 3-6 start.

## Open items

1. ~~Port and order hypotheses~~ — measured 2026-11-11: neither is the
   discriminator. The missing pieces were the 0x0203 deactivate, the 0x0303
   commit, the 100-byte APN field and the two 64-byte 0x8106/0x8107 fields.
   The port (5 or 6) and the TLV order do not change the answer.
2. AMMS/DRDI framing: what `ccci_rpcd_com` actually sends for
   `IPC_RPC_AMMS_DRDI_CONTROL`, and whether the MD asserts without it (E5 says
   something does; the assert is not yet attributed to a specific service).
3. FS protocol op codes and payload layout — one capture over `/dev/ccci_fs`
   would size item 6 properly.
4. `nvram_daemon` was present in the E5 run; its removal is untested. It is the
   cheapest next experiment and needs no new code.
5. Whether the kernel could take over the SAR table query and the AP property
   query, shrinking item 3 to AMMS/DRDI alone.
6. Tier B provenance: add `regulatory.db` to [sources.lock](../../sources.lock)
   as an upstream artifact, or build it from `wireless-regdb`; decide once.

## Evidence

(local workstation capture) holds the inventory with hashes
and the `no-rpcd` boot transcript. Nothing in that directory is tracked.
