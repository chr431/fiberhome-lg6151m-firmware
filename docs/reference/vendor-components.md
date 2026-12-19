# Vendor components and their replacement state

> The registry of every vendor component this device runs, what identifies it,
> and how far V5 has got in replacing it. A component counts as retired only
> when this table says so **and** the checks in "What retired means" pass.

## Why this file exists

The modem work kept rediscovering the same thing: a vendor component was
"gone" in someone's notes while it was still in the boot path, or a log said
one binary was running when another one was. Two of those cost a boot each
([investigation](../investigations/ccci-rpcd-fsd.md)). The only defence is a
registry that names each component by hash and states its replacement status in
one place, checked against the device rather than against memory.

## What this file owns, and what it does not

| Fact | Owner |
|---|---|
| Userspace vendor components: role and **replacement status** | **this file** |
| Identity of any binary that ships in the stock rootfs | [binary-inventory.tsv](binary-inventory.tsv) |
| Partition images and firmware blobs (modem, WiFi, LK, TEE, ...) | [firmware.lock](../../firmware.lock) |
| Why a component may be used at all | [ADR-0010](../archive/adr/0010-attended-vendor-first.md) |
| What "source-built" forbids | [ADR-0012](../adr/0012-source-built-implementation-boundary.md) |

Where the two inventories overlap - the daemons and the client are in both -
the byte count and hash below mirror the bundle's own `SHA256SUMS`, and must
agree with the row under the stock path in `binary-inventory.tsv`. If they ever
disagree, the device wins and both files are the defect. The device is also the
only place an unmodified copy of the bundle exists; nothing here is in git.

Firmware hashes are **not** repeated here. If a component in this table ships
with a firmware blob, the blob's row lives in `firmware.lock`.

## The bundle

All userspace components below come from one place on the device:
`/data/v5/p5bundle`, installed to `/data/v5/modem`. The bundle describes
itself as `not_for_shipping` and is the attended vendor-first set of
[ADR-0010](../archive/adr/0010-attended-vendor-first.md). It is **not** part of any
release image, and no row here grants permission to ship it.

Its own manifest is the source of the rows below; the device carries
`SHA256SUMS` beside the files.

## Status vocabulary

| Status | Meaning |
|---|---|
| `replaced` | A V5 source component does this job and is in the boot path now. |
| `instrument` | A V5 source component does this job, ships in the image, but the boot path still runs the vendor one. |
| `partial` | A V5 component covers part of the job; the vendor one is still needed for the rest. |
| `vendor` | No V5 replacement yet. |
| `rollback floor` | Deliberately kept; not a retirement target. |

## Registry

```tsv
component	bytes	sha256	role	replacement	status
ccci_fsd	147224	c1b6e095e56bc329717ee6a0829e718a22ecea20a62b5617566c8a4252808d98	File service behind the modem's NVRAM views (open/seek/read/write/close/size/move, create and remove directory, composite read and write; the attribute of a
path, a directory listing and a file's times since 2026-11-30)	v5mdfs	instrument
ccci_mdinit	68080	5003d2600663a9c2f0cbcebb9d490ca9fd777d75b4373c8453777421d68beb3c	CCCI bootstrap: sets boot data, starts the modem, waits for the NVRAM marker, declares the image, holds the monitor	v5mdboot	replaced
ccci_rpcd_com	67416	0ef3724245f0dc2f0d334ca3e0c81d36d83c26d19c3ff4692fa2815778ba1c65	CCCI RPC responder; copies the DRDI records out of the modem image into shared memory	v5rpcd	replaced
nvram_daemon	67744	a47a9b43ff0b3218ca4fc684ea752f1bfd917d2c7352b9bb46e81e4ae1470168	Waits for the modem's NVRAM readiness and writes the one-byte marker the CCCI daemons gate on	v5modem-nvram	replaced
mipc_wan_cli	134544	20f1357f0a8695c7a45e5ea7c1d2c75d149b6d8151526c285b3bc89e76f71838	Vendor data-call client (MIPC dial)	v5modemd	replaced
lib/libmipc_msg.so	67792	9c47689a97711a8e65ae109be9034fe29b8b3e854cb7f11656ed4b8e3cea1cf6	MIPC message encode/decode	src/libmipc	replaced
lib/libnvram.so	168088	57cc92efca2629398804646dd2d43f8fdd7ef444ec60c331826cca9b04a69b40	NVRAM record access helpers used by the vendor daemons	v5modem-nvram	partial
lib/libccci.so	67408	bbe0da6272ee1a7549249f0e24afe1d457dfaa334512aa31e0a4dfc53394101f	CCCI userspace library (open/send/receive on the CCCI nodes)	src/libmipc	partial
lib/libql_at.so	67328	9a40b2544bb506ce7d9a6ae4d3929902062c36beb06885df40093d3ff7deb4da	AT-command helper used by the vendor client	v5modemd	partial
install.sh	533	9576bedb3bf06fa3963378e16bc60f7f597acb3ea540c3c524d8837f27390cc3	Installs the bundle to /data/v5/modem	v5modem-up.sh	replaced
mount_vendor.sh	792	831c9d49fddb9c60b6a368904d61c40f508713814bb2bb8956748b6d023af1a9	Mounts the vendor rootfs p39	v5modem-up.sh	replaced
setup_links.sh	986	29f9cd725f4bc9f00446d756abff345417c58d6fb2a52a73344f0db784797900	Creates the device and block links the daemons need	v5modem-up.sh	replaced
start_vendor_modem.sh	898	4e7127c1fd5f13621da6b76a77304fe267ec48e1ccb87d888dddf4ab0176788a	Starts the vendor chain	v5modem-up.sh	replaced
stop_vendor_modem.sh	215	09572e30f03fb4b44dc3f92f9e695f94117a530928219cca0799273e5a563c95	Stops it	v5modem-up.sh	replaced
lib/ld-musl-aarch64.so.1	526728	542e5c08787bd59c27dd06cbe0fc8a725ab8897b19abeec2f77c8a8a4dcfb41a	Musl loader the vendor binaries are linked against	-	vendor
usr/sbin/iw	141608	562949b669a7784f979d1c10585c785d8821a8886aedc5c366d258d8752c8ccc	Creates the AP netdevs from the boot chain: phy0 interface add __ap (with and without a chosen address), and dev del to reap a stale one	v5wifid	replaced (alpha.24: deleted from the image by tools/build/rootfs_release.py, which fails the build if an artifact still lists it)
lib/libnl-tiny.so.1	67992	3181603a679501b7c8d5d80410702969c2c6b9a5e3631fbab7f8030505b3c099	Netlink runtime that only iw loaded	- (nothing else needs it)	replaced (alpha.24: deleted from the image with iw)
lib/libc.so	526728	542e5c08787bd59c27dd06cbe0fc8a725ab8897b19abeec2f77c8a8a4dcfb41a	Musl libc (same file as the loader)	-	vendor
lib/libgcc_s.so.1	132872	152dfa610a395b7992e407182826c361f2c364933b9581297eaf6565af16726f	Unwinder	-	vendor
lib/libjson-c.so.5	67704	51a62a9d7e2b8abdce59808f56357b6be20e564ef078923cb9862e6ebecb9c93	JSON, needed by the vendor daemons	-	vendor
lib/libasound.so.2	985456	98b3970e490f794eb3716f76480ba9c21aab0cd01e0552970160a11e38ee192e	ALSA, needed by the vendor client	-	vendor
lib/libdtmf_detect.so	68000	4176edfbb539e3f2764b25c6734ca005b2c81044d15888dc90502b67d581de8a	DTMF detection, needed by the vendor client	-	vendor
lib/libfile_op.so	132968	935e47e1c81442409bdb5e9f188178793ab2d7ebac858c8644f155d177fe2ae3	File helpers used by the vendor daemons	-	vendor
lib/libubox.so.20230523	67480	ead5d46d7aed2ffd630e94b4d58c77222248ae0627873e40beda1644b0723db2	OpenWrt support library; the image has its own copy	-	vendor
lib/libubus.so.20230605	67568	78b2179e3a5b6991f6024eff0ce1b536ac182b034d14b979768c865d769e479f	ubus IPC; the image has its own copy	-	vendor
lib/libuci.so	67496	a4b4bfb9cfa987727c079077c93174ceab65b760427fe77604fe9f80eeaf6619	UCI config; the image has its own copy	-	vendor
```

The vendor rootfs itself is a separate thing: kernel 5.15.134 with rootfs `p39`.
Since [ADR-0050](../adr/0050-dual-v5-ab-slots.md) both slots carry V5, so it is
not resident in normal operation - a round trip
([ADR-0051](../adr/0051-stock-v5-round-trip.md)) writes it into a slot and back
again. Its one boot-path read is the modem's operator data: `/vendor/etc/md` is
served from `/data/v5/firmware/vendor-md.sq`, and `p39` is mounted only when
that archive is absent ([ADR-0049](../archive/adr/0049-modem-operator-data.md), amended
by ADR-0050 section 2). It is **not** a retirement target.

## What "retired" means

A row may move to `replaced` only when all four hold, and the evidence for
each is written down in the change that moves it:

1. **No process.** The binary appears in no process's `argv` on a normal boot.
   Compare `argv` tokens - `pgrep -f`, `pidof` and `ps | grep` all match
   anything that *mentions* the name, including the shell that ran the check.
2. **No reference.** No script in the boot path names it, including the
   `/data` override hooks.
3. **Served, on the device.** A source component does the job and has been
   exercised on hardware, not only in a host test.
4. **Removal changes nothing.** With the file deleted, the boot outcome and the
   capability are the same as with it present.

Until 3 and 4 hold, the status is `instrument`, however much of the contract
the source component covers.

## Verifying a component

    ssh <device> "cd /data/v5/modem && sha256sum <component>"

Compare with the row. **Never** identify a running component from its log file:
the logs under `/data/v5/logs` are appended across boots and survive the daemon
that wrote them, so a log can name a binary that has not run for days. That
mistake is recorded in [the investigation](../investigations/ccci-rpcd-fsd.md)
and cost a wrong conclusion about which RPC daemon was being tested.

## Current picture

- **B2 is 0** (2026-12-03, [ADR-0053](../adr/0053-modem-vendor-exception-ends.md)).
  Measured on `5.0.0-alpha.43.dev.4`: no process of the boot runs a vendor
  binary (every executable is in the read-only rootfs, judged by `argv`
  tokens), the image carries none, and `md1:4` with the bearer is served.
  The vendor bundle is on `/data/v5/p5bundle` and under `/data/v5/modem` only -
  the substitution cell's control, selected by `V5_RPCD_IMPL`, `V5_MDFS_IMPL` or
  `DAEMONS` alone - and no release image carries it. Evidence:
  (local workstation capture), `beta-probe-6.txt`.
- **Replaced (5):** `ccci_mdinit`, `nvram_daemon`, `mipc_wan_cli`, the four
  bundle scripts, all by `v5modem-up.sh` and the `v5*` daemons beside it, and -
  since 2026-11-15 - `ccci_rpcd_com`, whose source counterpart `v5rpcd` is the
  **default** for its role.
  - The responder's promotion is a whole-baseline regression in exactly the
    configuration being promoted (`V5_RPCD_IMPL=v5`, `V5_MDFS_IMPL=vendor`):
    `md1:4`, the DRDI window `crc=91250b18`, the bearer, 0 % packet loss, and a
    twenty-sample hold sixty seconds apart with both roles alive and every
    failure marker flat ([round forty-seven](../investigations/ccci-rpcd-fsd.md)).
    Its three proof parts are contract, replay (45 exchanges, none unexplained)
    and that hold.
- **Instrument (1):** `ccci_fsd`'s counterpart `v5mdfs` serves the whole measured
  file-service contract and its replay is green, but part three of
  [the protocol](../archive/reference/substitution-protocol.md) is **open**: a cold boot
  with it never reaches `md1:4`. Two vendor control boots from one restored state
  agree for **206 reply ops** with 0 shape differences, and round forty-eight
  measured the last comparison that was missing - the modem's **request** stream -
  plus both directions of the one request a cell boot stops on: the same 112-byte
  request (flag, offset, length, stamp) and the same 56-byte reply, while the
  modem's own file-op trace agrees for **1,078 lines** and then splits at one line
  (`FS_OP_CMPTREAD[fs_ret:-9]@708` on the vendor's boot against
  `NV_ASSERT:[result:0x228B]` on ours). Latency is eliminated by measurement
  (2,229 us against 288 us, and pacing it changes nothing), so the remaining
  difference is the modem's own `dev_fs.c` branch - firmware, not this daemon
  ([rounds forty-six and forty-eight](../investigations/ccci-rpcd-fsd.md)). The
  vendor binary is still the control a promoted `v5mdfs` has to beat, and it is
  what the substitution cell selects (`V5_MDFS_IMPL=vendor`); it is **not** what
  the image runs. `SHIPPED_MDFS=v5` in
  [v5modem-up.sh](../../openwrt/feed/lg6151m-modem/files/lg6151m-modem-up), and the 2026-11-16 probe of
  the slot-A boot found `v5mdfs --serve` running (pid 1257) with no vendor
  binary anywhere in the image - `ccci_fsd` exists only on `/data/v5/modem`,
  which is the cell's lane. The same chain was read again on
  `5.0.0-alpha.43.dev.4` on 2026-12-03: `v5rpcd` (pid 1564), `v5mdfs --serve`
  (1572), `v5mdboot --start` (1609), no vendor process.
- **Instrument, WiFi (2026-11-16):** `iw` and the `libnl-tiny` only it loaded.
  Their counterpart `v5wifid` does the three nl80211 calls `S35lan` needs, and
  it was proved on the device: netdevs created and deleted in both directions
  against the vendor tool, then the live AP itself rebuilt with it
  ([the investigation](../investigations/iw-replacement.md)). It stays
  `instrument` for one reason only - the image that ships it has not booted
  yet. Alpha.23 still carries `iw`: the overlay stopped staging it on
  2026-11-16, but the base was the previous image, which still carried both
  files. `rootfs_release.py` now deletes them from the assembled tree and fails
  the build when the packed image still lists one, which makes the alpha.24
  image the first with no vendor userspace in it.
- **Vendor (11):** the musl runtime and the dependency libraries. They retire
  with the last vendor binary that needs them, not before.
- **Still open:** two components, both held open by proof rather than code -
  the file service (`ccci_fsd`, below) and the WiFi pair (`iw`/`libnl-tiny`,
  one image boot away). The file service, for the reason
  above, and it is not a daemon defect the evidence can still name: its contract,
  its replay, its wire in both directions, the modem's whole request stream (no
  op, count, element length or handle differs in frames 0-37 of two cold boots)
  and its latency are measured, and the branch that fails is inside the modem -
  and the musl runtime that retires with it. The measurement was taken on slot
  A running `5.0.0-alpha.24` (`_local/flash-state.tsv`, the p26 row
  at that date), and that boot carried no vendor *daemon* (`v5rpcd` pid 1249,
  `v5mdfs --serve` pid 1257, `v5mdboot --start` pid 1294). No vendor daemon is not the same claim as
  no vendor binary: the same `/usr/sbin` holds `iw` and `/usr/lib` holds
  `libnl-tiny.so.1` until alpha.24 - the set judged on 2026-11-16 was the modem
  chain, not the image, and that is how both files outlived three releases.
