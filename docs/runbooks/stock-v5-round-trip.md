# Stock and V5: the round trip

> **One unified tool, two directions, one rule.** [ADR-0051](../adr/0051-stock-v5-round-trip.md)
> decides what each direction writes; this runbook is how `v5trip.py` (preserved on `release/5.0`; superseded on `main` by `stocktrip.py`)
> is run. The rule is the forced backup: `v5trip.py` never writes a partition until it holds a verified
> copy of every byte it is about to destroy, and refuses when the two ends
> of a copy disagree. The vendor firmware itself is never in the repository -
> the tools carry its digests ([firmware.lock](../../firmware.lock)), and the
> bytes come from the operator's own archive or are pulled directly from the RP0103 device.

## Scope

Moving one box between the vendor firmware **RP0103** (`/etc/release`
`BUILDNUM 92249`) and V5 (`--bundle <.v5u>`, `--boot`/`--rootfs`, or `--backup`):

| direction | command | needs | writes |
|---|---|---|---|
| V5 → stock | `python3 tools/devkit/v5trip.py to-stock --yes` | key-only SSH (no serial, no power-cycle) | the inactive slot pair, then the vendor mirror does the rest (`--clean-v5-data` optional) |
| stock → V5 | `python3 tools/devkit/v5trip.py to-v5 --yes ...` | serial console, then SSH (`--reboot manual`) | the active pair in the LK raw shell, then the peer slot over SSH |
| V5 → stock (V5 unreachable) | `v5trip.py to-stock --via serial --yes --backup <dir>` | serial console, whole capture of this box | all four slot partitions |
| inspect / verify | `v5trip.py status` / `v5trip.py verify` | SSH/HTTP for `status`; offline for `verify` | nothing (read-only) |

What it is not: an upgrade, a downgrade or a first install. A box that never
ran V5 gets the V5 pair from the PC ([`depot.py`](../../tools/devkit/depot.py))
and starts with no V5 settings; a box that ran another V5 build comes back on
the build it left, not on a newer one. For a newer build, deploy after the
return ([update.md](update.md)).

## Preconditions

**The box** (for V5 → stock): reachable over key-only SSH; `v5update status`
says `pending=none` and `v5slot status` says `trial=none`; the inactive slot's
`try` byte is below `0x04`; `/data` has 192 MiB free (56 MiB more when the
return pair is not on `/data` yet). Both tools check all of it and refuse
before they write.

**The stock archive**, on the PC outside the repository:
`_local/backup/stock-slot-b/stock-p38-boot_b.img` and
`stock-p39-rootfs_b.squashfs`. `to-stock` requires them upfront and checks
them against `firmware.lock`; during first-time `to-v5` on a pure RP0103 box,
if `_local/backup/stock-slot-b/` does not exist yet, Hop 1 verifies the box's
active partitions against `firmware.lock` and automatically pulls & verifies
both files into `--stock-dir` over HTTP [`depot.py`](../../tools/devkit/depot.py).

**The V5 pair**: the return ticket on the box (`/data/v5/update/bundle` or
`/data/v5/roundtrip/ticket.tsv`), `--bundle <.v5u>`, `--boot`/`--rootfs`, or
a `to-stock` capture (`--backup`). `v5trip.py` enforces the 32 MiB `ANDROID!` +
MTK `cert1` boot check and the rootfs four-fold gate on every image (`VERSIONS.tsv`
ledger is checked by default; `--allow-custom` permits local developer builds).

**For the serial path**: `to-v5` requires the soldered internal UART header
([docs/access.md](../access.md#hardware-prerequisite-uart-header)) and a free
serial console (e.g. `--port COM6` on Windows or `/dev/ttyUSB0` on Linux).
`to-v5` uses `--reboot manual`: once the Ctrl-C trap is
armed, click Reboot in the vendor gateway web UI or power-cycle the box to enter LK.
A hard power cycle still requires explicit operator notice ([AGENTS.md](../../AGENTS.md) section 6).

**Disk on the PC**: 352 MiB per capture (two boot images of 32 MiB, two rootfs
images of 128 MiB, four mcf images of 8 MiB), under `_local/backup/trips/`.

**The wire**: the PC's Ethernet takes its address from the box's DHCP. The
vendor firmware does not have to answer where V5 did - RP0103 came up on
`192.168.8.1` here while `/data/config/network` on the same box said
`192.168.1.1` - so `trigger` never assumes the address: it looks for HTTP on
`--host`, on `--stock-host` when given, and on the gateway of the lease the PC
receives while the box comes back. A PC with a static address on that port
needs `--stock-host`.

Every command takes the [device lock](../access.md) and releases it when it
ends, however it ends.

## Procedure

### A. V5 → stock, no serial

```bash
python3 tools/devkit/v5trip.py to-stock --stage prepare --dry-run --yes
python3 tools/devkit/v5trip.py to-stock --stage all --yes
# Clean factory restore (erases /data/v5 user state after forced backup succeeds):
python3 tools/devkit/v5trip.py to-stock --stage all --clean-v5-data --yes
```

**`prepare`** - about 92 s, the box stays on V5 throughout:

| step | what | refuses when |
|---|---|---|
| 1 | the forced backup: [`tripbackup.py capture`](../../tools/devkit/tripbackup.py) reads p25/p26/p38/p39/p7/p8/p9/p10, the ten bootctrl bytes, the box state, an identity digest and both settings sets into `_local/backup/trips/<stamp>-to-stock/`; every item is hashed on the box and again on the PC | any digest disagrees; or the capture's slot hashes are not what `v5slot status --hashes` prints now (pass `--backup` to reuse an earlier capture only if it still matches) |
| 2 | the return ticket: `/data/v5/update/bundle` still holds the running pair (nothing to do), or a copy goes to `/data/v5/roundtrip/`; either way `ticket.tsv` records its digests and paths | `/data` is too full for the copy, or the copy does not hash as the running pair |
| 3 | the stock pair: the squashfs extent is zero-padded on the PC to the whole 128 MiB and must then hash as `rootfs_stock`; [`push.py`](../../tools/devkit/push.py) stages both under `/data/v5/roundtrip/`, and the box hashes them again | the padding does not reproduce the lock's digest, or the staged files differ |
| 4 | a record of the sixteen twin pairs the vendor mirror will walk | - |
| 5 | `v5slot write-inactive … --allow-vendor-forensics` writes the stock pair into the inactive slot and reads it back whole - once buffered, once with `O_DIRECT`: the medium is the arbiter, a buffered answer that disagrees is read again (three times at most), and every value read goes into `report.json`; the staging is removed | the read-back is not the RP0103 pair |

Until here nothing is lost: the inactive slot can be given back its capture
with the same `v5slot write-inactive`.

**`trigger`** - single soft reboot with `--uncommitted` (~2 min on current `v5slot`),
or ~20 min fallback via `boot-hang=3` on older images; this is the point of no
return for the V5 image on the active slot:

1. it re-reads the state and the ticket: idle, the inactive slot is the stock
   pair whole, and the return ticket on `/data` still hashes as the running pair;
2. with `--trigger-mode auto` (default), it checks `v5slot --help`:
   - if `--uncommitted` is present (`--trigger-mode switch` requires it), it
     runs `v5slot switch <peer> --uncommitted --allow-vendor-forensics --yes`
     (setting target priority `0x0f`, `SUCCESS=0x00` while keeping the V5 slot
     healthy at `0x0e, try=0, succ=1`) and soft-reboots once;
   - otherwise (`boot-hang=3` fallback, `--trigger-mode hang`), it writes `3` to
     `/data/v5/run/boot-hang` (requiring inactive `try < 4`) and soft-reboots;
     after three ~4 min hung boots Preloader falls over to the stock slot;
3. the stock firmware boots on the other slot and repairs it the vendor way:
   `S99zmtk_boot_done` sees `SUCCESS != 0x01` (or peer `TRY > 3`) and calls
   `ab_image_sync` to copy all sixteen partition pairs across
   ([the audit](../investigations/ab-slot-vendor-overwrite.md)). When it is
   done **both slots hold RP0103**, bootctrl reads
   `0e000100000f00010000` (or `0f000100000e00010000`), and `/data` is untouched;
4. the tool watches: SSH goes down, stays silent, and [`stock_web.py`](../../tools/devkit/stock_web.py)
   discovers the vendor HTTP UI across host interfaces. It then waits `--settle`
   seconds (default 60) and looks for SSH once more.

| exit | meaning | the box is |
|---|---|---|
| 0 | the vendor firmware is up: HTTP answers, SSH is silent | both slots stock |
| 6 | V5 answered SSH again (the hang request was dropped, or the stock slot did not take over), or nothing answered for `--wait` seconds | on V5, the stock pair still in the inactive slot; `trigger` can be run again - or on stock at an address the PC cannot reach: read the lease, pass `--stock-host` |
| 2 | a refusal before the reboot | unchanged |

The outcome is one of two whole states. There is no half-stocked box: either
the stock slot boots and mirrors, or V5 comes back on its own slot.

### B. stock → V5

```bash
# Return trip (using prior to-stock capture and restoring V5 settings):
python3 tools/devkit/v5trip.py to-v5 --yes \
    --backup _local/backup/trips/<stamp>-to-stock --restore-settings

# First install from pure RP0103 stock using a signed .v5u release bundle:
python3 tools/devkit/v5trip.py to-v5 --yes --bundle <path-to.v5u> --key _local/keys/v5-agent-ed25519
```

or with custom build images: `--boot out/release/boot-<gen>.img
--rootfs out/release/rootfs-<version>.squashfs --allow-custom`.

By default `to-v5` uses `--reboot manual`: once the Ctrl-C trap is armed on the
serial port, reboot from the stock gateway web UI or power-cycle the box to
catch LK. During Hop 1 on a fresh install, `v5trip.py` also pulls RP0103 into
`--stock-dir` if missing and stages `--ssh-pubkey` (or `<--key>.pub`) to
`/data/v5/etc/authorized_keys` so Hop 2 SSH works even on keyless `prod` images.

**Hop 1 - the LK raw shell, about four minutes, COM6.** On stock the raw
shell is the vendor kernel (`5.15.134`) over the vendor rootfs: busybox
`v1.36.1`, `sha256sum`, no `base64` applet, and an OpenSSL 3 whose
`openssl base64` reads stdin and refuses a file given as a bare argument -
every encoder the tools run is fed through a pipe for that reason.

| step | what | refuses when |
|---|---|---|
| trap | the Ctrl-C barrage catches LK (`--reboot manual`: gateway UI reboot or power-cycle); `init=/bin/sh` | LK is not caught in `--trap-timeout` |
| forced backup | the active pair is hashed on the box and must match RP0103 in `firmware.lock` + `BUILDNUM 92249`; if `--stock-dir` is empty, RP0103 boot+rootfs are pulled over depot first; `/data/config` is pulled off the box | another build, or pull fails |
| ssh key & images | stages `--ssh-pubkey` to `/data/v5/etc/authorized_keys`; return ticket on `/data` verified if present, else HTTP depot (or `--transfer serial`) | staging fails |
| warm | every file on the running rootfs is read once, so what runs afterwards comes from page cache | the read fails |
| write | [`lk_flash.py`](../../tools/devkit/lk_flash.py)'s plan: the rootfs, then the boot image, each read back against its digest; then bootctrl for the **same** slot | any gate; bootctrl is written last |
| reboot | `reboot -f`, else serial SysRq, else prints manual power-cycle prompt | - |

**Hop 2 - SSH, about three minutes:**

| step | what | refuses when |
|---|---|---|
| wait | SSH answers and `/proc/cmdline` names the slot hop 1 wrote | the box came back on the other slot |
| forced backup | the other slot, still stock, is captured whole into `_local/backup/trips/<stamp>-to-v5-peer/` | the capture fails |
| pin | `vendor-md.sq` is in place and pinned ([ADR-0050](../adr/0050-dual-v5-ab-slots.md)) | it is missing and no local copy hashes as the lock says |
| write | `v5slot write-inactive` with the V5 pair, read back | the read-back differs |
| home | on slot B the box is switched back to A and soft-rebooted | it does not come back on A |
| settings | the V5 settings on the box are hashed; when they differ from the capture's `settings-v5.tgz` it is restored and the box is soft-rebooted (they differed after the stock interlude: the restore ran) | the restore fails, or the box is another unit |

What the trip leaves: slot A byte-identical to the `to_stock` capture (both
partitions whole, p25 `f2c50ed4…`, p26 `184b07cb…` here), and slot B holding
A's pair - B had the older build before, by design both slots come back on the
one the box left. The bytes between a V5 rootfs extent and the stock extent on
the same partition are the stock image's own, there from the factory: no V5
write goes past the extent, and the whole-partition digest of a slot shows it.

`--rehearse` runs hop 1 on a V5 box with the box's own pair and stops there:
the same trap, the same gates, the same write, byte-identical content. It is
how a change to the tool is proved without leaving V5.

| exit | meaning |
|---|---|
| 0 | both slots hold V5, A is active, no trial |
| 2 | usage, no `--yes`, or the pair failed the ledgers before anything was opened |
| 3 | the device lock is held by another session |
| 4 | the raw shell was not reached; nothing written |
| 5 | a forced-backup gate refused; nothing written |
| 6 | the write, the read-back or hop 2 failed - read the report before you touch the box |
| 7 | every gate passed, but the box needs a power cycle to come up |

### C. the serial fallback

For a box V5 can no longer be reached on - no SSH, no update chain - and the
one case where bootctrl is pointed at a stock rootfs from outside `v5slot`.

```bash
python3 tools/devkit/v5trip.py to-stock --via serial --yes --backup _local/backup/trips/<stamp>-…
```

It is the trip of last resort, and its gates are why it is safe:

- `--backup` is required and must be a whole capture of **this** box; in the
  raw shell each of p25, p26, p38 and p39 is hashed and must equal the capture
  before anything is written;
- the V5 settings are pulled off the box over the console into the capture
  directory (`settings-v5.serial.tar`);
- the stock pair is staged under `/data/v5/roundtrip` from a depot or the
  console, and the running rootfs is read into the page cache;
- [`lk_flash.py`](../../tools/devkit/lk_flash.py)'s plan writes both rootfs
  partitions, then both boot partitions, each read back against `firmware.lock`,
  and writes bootctrl for A **last**: a stock p26 is only ever pointed at after
  it exists and was read back.

## Abort conditions

| the tool says | where it stopped | what is on the box | what to do |
|---|---|---|---|
| `REFUSED: … nothing written` | a gate before the first write | exactly what it was | fix the reason, run again |
| `prepare` exit 4 | the backup or the staging | V5 on both slots, maybe staging files under `/data/v5/roundtrip` | free space, or find why the capture disagrees; `rm` the staging |
| `prepare` exit 5 | the write or its read-back | the inactive slot may hold a partial stock pair; the active slot is V5 | read `v5slot status --hashes`; give the inactive slot its capture back with `v5slot write-inactive` |
| `trigger` exit 6 | V5 came back | V5 active, stock in the inactive slot, `boot-hang` spent | read why: `try` of the inactive slot, the stock pair's digests |
| `to_v5` exit 5 | the forced backup | stock, untouched | the box is not RP0103, or `/data` could not be read |
| `to_v5` exit 6 after the write | the read-back, or hop 2 | the written slot may be unusable; the other slot is stock | the box boots stock from the other slot (Preloader falls back after three attempts); the capture of the other slot and the `to_stock` backup are on the PC |
| `to_v5` exit 6 in hop 2 | after the hop-1 slot came up | V5 on one slot, stock on the other | nothing is lost: `v5slot write-inactive` the pair again from the ticket |
| `to_v5` exit 7 | every gate passed | V5 written, box not rebooted | power-cycle it |
| Ctrl-C | anywhere | the lock is released; a write that was cut short is caught by the read-back on the next run | re-run; each tool re-verifies before it writes |

A raw-shell session is one port session from trap to reboot. On the vendor
kernel closing COM6 panics PID 1; on the V5 kernel it does not - a box left
that way sat six hours in a silent shell on 2026-12-03, with only the power
LED on. Either way the tools end every session with a reboot whose marker
they have seen ([lk-raw-shell](lk-raw-shell.md)).

## Measured

Measured on 2026-12-08 (`v5trip.py`, `alpha.48.dev.10` <-> RP0103, device-verified `switch-uncommitted`):

| step | cost |
|---|---|
| `to-stock --stage all --trigger-mode switch` (mandatory backup + push/write + single soft reboot + wait for stock HTTP 200 and 60 s settle) | 5 min 10 s (~2 min 47 s from offline to stock HTTP 200 + 60 s settle) |
| `to-v5` full return-ticket path (Hop 1 + Hop 2 sync peer slot + restore settings; both slots verified synced from stock RP0103) | 6 min 55 s (Leg 2) / 7 min 50 s (Leg 4) |

2026-12-03, one box, A on `5.0.0-alpha.43.dev.2`; (local workstation capture).

| step | cost |
|---|---|
| baseline capture, 13 rows, busybox `sha256sum` | 3 min 33 s |
| the same with `v5sha256` (AF_ALG, where the box has it) | 37 s |
| the sixteen twin pairs | 295 s → 5 s with `v5sha256` |
| `prepare --dry-run` / `prepare` | 69 s / 92 s |
| `trigger --dry-run` | 11 s |
| the hang sequence | three boots of about 4 min; the vendor firmware answered HTTP within 19.5 min of the request |
| `to_v5.py`, the whole return | 440 s (146 s when it refused at the settings pull) |
| one 128 MiB partition, whole | `v5sha256` 1.2 s buffered, 1.0 s direct; busybox `sha256sum` 66 s |
| console upload, verified | 31.7 KiB/s - why the return ticket is worth keeping on `/data` |

## Evidence

Each run writes a directory under `_local/evidence/<stamp>-<cmd>/`:

- `v5trip.py to-stock`: `report.json` (state before/after, ticket, twin pairs,
  outcome; `--via serial` adds the raw console log and `plan.sh`);
- `v5trip.py to-v5`: `report.json`, the raw console log, `plan.sh`, and
  `settings-stock.tar`;
- `tripbackup.py`: the capture directory itself (`manifest.tsv` and `SHA256SUMS`
  written only when every item agreed; `v5trip.py verify --backup <dir>`
  re-judges it without a device).

Update `_local/flash-state.tsv` and
[project-state.md](../reference/project-state.md) in the change that reports
the trip.
