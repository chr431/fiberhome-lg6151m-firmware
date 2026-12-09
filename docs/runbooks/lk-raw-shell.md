# LK serial console: catching the bootloader and getting a root shell

> Tools: `tools/devkit/lk_console.py` (transport), `lk_write.py` (files),
> `lk_flash.py` (partitions, gated), `lk_bootctrl.py` (boot flags). This runbook
> is the single place that describes the sequence, the pitfalls and the safety
> rules. If you find yourself rebuilding the Ctrl-C timing or a `dd` recipe by
> hand, stop and use the tools — the mechanisms in them were each paid for with
> a bricked boot partition.

## 1. Why this exists

The vendor boot chain exposes a debug console on the 921600 8N1 UART (COM6 on
the bench). Interrupting LK and injecting `init=/bin/sh` boots the Linux kernel
with a root shell as PID 1 instead of the vendor userspace. That is the only
channel that can write block devices while the flashed A-slot image is broken,
so it is the recovery path for a bad p25 write, and it is also how the P0.2
bootctrl drill works.

This was rebuilt by hand three separate times (2026-11-08/09). Every failure
mode that cost time is written down below so it happens once.

## 2. Prerequisites

- PC with the UART adapter on COM6 @ 921600 8N1 (CH340 on this bench).
- No other process holding COM6: the serial broker `_local/tools/devd.py` must
  be stopped first (`python _local/tools/devctl.py shutdown`, or kill the job).
- A power cycle to start: the board is on the serial-controlled mains socket, so
  it is a command (power-cycle) and nobody has to stand at the
  board.
- The image or partition you intend to write, with its SHA-256 recorded.

## 3. Procedure

```bash
# 0) free the port: nothing else may hold COM6
python _local/tools/devctl.py shutdown        # if the broker is running

# 1) arm the trap only, then power-cycle the device when it prints the prompt
python tools/devkit/lk_console.py --trap-only

# 2) full run: trap -> init=/bin/sh -> raw shell -> environment
python tools/devkit/lk_console.py

# 3) trap + raw shell + /data mounted (mmcblk0p46 at /mnt/data)
python tools/devkit/lk_console.py --mount-data

# 4) run a list of shell commands once the shell is up
python tools/devkit/lk_console.py --mount-data --cmdlist _local/work/x.cmds

# 5) upload small files (verified, md5 veto, no reboot)
python tools/devkit/lk_write.py --yes --resume gw/v2.sh /data/gw/v2.sh

# 6) write partitions behind hard gates (the only supported way to touch p25/p26)
python tools/devkit/lk_flash.py --yes --resume \
    --part p25=/data/v5/update/boot-v5-signed.img \
    --sum p25=sha256:f89eae670874bda9d332dcdc77410b0d1c648b354d9a92eacda9e581201f69d8 \
    --sum p25=md5:a1fb27e17dffc4d304ece0d75fa23cd3 \
    --part p26=/data/v5/update/rootfs-v5.0.0-alpha.7-final.squashfs \
    --sum p26=sha256:04d4f858ed14185e85c402d2d366058c7b12e8bd49b4efc5e9f1d0f54ae7ed1e \
    --bootctrl a --reboot

# 7) read the generated plan without touching the device
python tools/devkit/lk_flash.py --part p25=/data/x.img --sum p25=md5:... --print-plan
```

On Git Bash / MSYS the shell rewrites `/data/...` arguments into Windows
paths before Python ever sees them. Prefix every `lk_flash.py` and
`lk_write.py` call that carries a device path with `MSYS_NO_PATHCONV=1`.

Expected console markers:

| Stage | Marker |
|---|---|
| LK trapped | `entering main console loop` (or `PINTEST`) |
| cmdline injected | `kcmdline_print: ... init=/bin/sh` |
| kernel hands over | `Run /bin/sh as init process` |
| shell ready | `~ #` (busybox ash, no job control) |

## 4. Hard-won rules (do not silently change these)

| Rule | Why |
|---|---|
| Ctrl-C barrage at **15 ms**, never pause it while waiting | A 50 ms barrage, or stopping on first output, misses the LK window (measured 2026-11-09) |
| Confirm on `entering main console loop`, not on a regex over kernel text | Kernel boot logs were mistaken for LK, so the injected cmdline went to the kernel and did nothing |
| `kcmdline append init=/bin/sh` must be verified with `kcmdline print` | The shell echo of the command is not proof that LK accepted it |
| `repeat 2000 heap alloc 65536` is mandatory | The console loop only exits when its parser fails to allocate |
| Mount `/proc` **before** `echo 0 > /proc/sysrq-trigger` | Reversed, the console goes silent before proc exists and nothing else works |
| Never hard-code partition minors; read `/proc/partitions` and `mknod` | `devtmpfs` is usually absent (`MDEV_255`) and minors drift between boots |
| Confirm commands with `echo MARKER_$?` | `cmd && echo MARKER` is fooled by the echoed command line |
| No `/dev/null` until `prepare()` has run: no redirection before that, and never one into the rootfs | The raw rootfs is read-only. `prepare()` puts a tmpfs on `/dev` where the kernel has no devtmpfs, makes `null`, `zero`, `console` and `ttyS0`, and proves a background job runs. Until 2026-12-04 its two `mknod`s ran on that read-only rootfs (`NUL_1`, `ZER_1`) and `devtmpfs` failed with them (`MDEV_255`), and it reported neither: four sessions in one night lost every background job to `can't open /dev/null` |
| Send characters at 6 ms pacing | Faster pacing drops characters on the LK console |
| Never print raw console bytes without an error handler | A `UnicodeEncodeError` on a GBK console killed the trap at the exact moment LK appeared (2026-11-09); every tool reconfigures stdout with `errors="replace"` |

## 5. Mounting /data from the raw shell

`/data` is `/dev/mmcblk0p46` (ext4). `link.mount_data()` implements the proven
route:

```sh
umount /mnt/data; umount /mnt; mount -t tmpfs tmpfs /mnt; mkdir -p /mnt/data
set -- $(grep mmcblk0p46 /proc/partitions)
mknod /mnt/dp b $1 $2
mount -t ext4 /mnt/dp /mnt/data
echo DM_$?
```

If that fails, the tool scans minors 2..59 on major 259 and stops on the first
successful `mount`. It never guesses: a failed scan leaves `/data` unmounted and
the caller must not write anything.

## 6. Writing a partition (p25 / p26)

Do not hand-write `dd` sequences on the console. `lk_flash.py` generates a plan,
uploads it through the verified writer, runs it on the device, and polls one
log file. The plan refuses to write when any of these is false:

1. the source exists under `/data`;
2. `wc -c` of the source equals `blocks * 1024` from `/proc/partitions`
   (a boot image must be written whole - LK hashes all 32 MiB);
3. the block node comes from `/proc/partitions`, never a hard-coded minor;
4. after `dd` and `sync`, a full read-back hash equals every `--sum` given
   (`sha256sum` when the busybox has it, `md5sum` otherwise);
5. bootctrl, if requested, reads back as the expected 10 bytes at offset 2060.

Any failure prints `GATE: <reason>` and exits **before** bootctrl is touched, so
slot B stays bootable. `--reboot` is opt-in: a verified write can be inspected
first. The generated plan is kept under `(local workstation capture)>.sh`
so an incident can be replayed line by line.

## 7. Safety invariants

- `p39` is never written. The raw eMMC device (`/dev/mmcblk0`) is never written.
- bootctrl is only ever the 10 bytes at p1 offset 2060..2069.
- Every write is preceded by an on-device hash check of the source image and
  followed by a read-back hash check of the destination.
- A mismatch stops the procedure and leaves the console open for a human.

## 8. Evidence

Every run writes raw console bytes to `(local workstation capture)>.raw`
and the tool's own decisions to stdout. Keep the raw file: it is the only proof
of what the console actually said.

## 9. Known limitations

- The trap is usually described as power-on only. **Measured otherwise:** a
  soft reboot lands in it - on the vendor slot (2026-11-12,
  [vendor-slot-operations](vendor-slot-operations.md)) and on V5 slot A
  (2026-12-03, first try: `reboot` over SSH, LK caught seconds later), which is
  what [drill.md](drill.md) has relied on for every flash and what
  [access.md](../access.md) section 9 documents. A **wedged** box is the case
  for the mains socket, because it has no shell left to reboot from.
- A raw-shell session is never ended by closing the port. On the vendor kernel
  the shell then read EOF and panicked; on the V5 kernel it stayed alive and
  silent for six hours on 2026-12-03 ((local workstation capture)).
  A tool ends its session with `reboot -f`, the serial SysRq, or the socket,
  and waits for the boot ([vendor-slot-operations](vendor-slot-operations.md),
  rule 1).
- `init=/bin/sh` boots the kernel but no services, so there is no network and
  no `/dev/null`; everything must be done over this one console.
- If the kernel panics (for example because the shell exits), LK will fall back
  to the other slot on the next boot; that is expected, not a new fault.

## 10. Field notes from the 2026-11-10 botched-A-slot recovery

These cost a whole night; they are facts, not hypotheses.

| Observation | Consequence |
|---|---|
| `kcmdline append <arg>` takes **one** argument: `kcmdline append root=/dev/mmcblk0p26 rootwait` silently keeps only the first token | append one token per call and verify each with `kcmdline print` (the tool does) |
| LK substitutes the root for the slot it picked: `old_arg: root=/dev/mmcblk0p24, new_arg: root=/dev/mmcblk0p39` | with `bootslot=b` the kernel always comes from p38 and the rootfs from p39, whatever the DTB says |
| A boot image whose DTB has **no `root=`** boots a kernel with no init: the UART only echoes CRLF, no prompt, no logs | append `root=/dev/mmcblk0pNN` from the LK console instead of assuming LK will fall back to slot B |
| LK falls back to slot B only when slot A fails its **hash** check; a valid-but-unbootable A image is booted and hangs | a bad kernel is not self-healing - plan the `kcmdline` rescue before flashing |
| Under `init=/bin/sh` the vendor rootfs has an empty `/dev`: no `/dev/null`, no `/dev/mmcblk0pNN`, no `devtmpfs` | build nodes from `/proc/partitions`, and create `/dev/null` before using `&` - on a tmpfs mounted on `/dev` first, since `mknod` on the read-only rootfs fails (the tool does, and exits 5 `RAW /DEV NOT USABLE` when a job still cannot run) |
| That shell has `md5sum`, `dd`, `mknod`, `cmp`, `head` but **no** `sha256sum`, `hexdump`, `curl` | the plan falls back to md5 and verifies bootctrl with `cmp` instead of `hexdump` |
| `/data` does not exist in the raw shell; the partition is mounted at `/mnt/data` | plans must relocate `/data/...` to `/mnt/data/...` |
| `eth1` exists but has no carrier under `init=/bin/sh` (vendor DSA init never runs) | the V4 `curl from a PC depot` path is unavailable here; large payloads need a booted system |
| A failed plan leaves the raw shell **alive** | re-run with `--resume`; only a fresh trap needs a power cycle |
| `p26` is a 128 MiB partition holding a 5,967,872-byte squashfs | hash exactly `FS` bytes with `head -c`; only `p25` must be exactly 32 MiB |
## 11. Hazard: a vendor-slot fallback reverts slot A

Observed on 2026-11-09 (twice). When slot A fails to boot and LK falls back to
slot B (vendor OpenWrt), the vendor side restores **both** A-slot partitions:

| Partition | After the fallback |
|---|---|
| p25 | the stock boot image: `50a0cea5de78a61c5aeb6bd6ae4e665fb820dd0e3d5d5e6931538492f7f02844` |
| p26 | the vendor rootfs, byte-identical to p39: `f07559293a0d208c143ff0b3d418795b0ddc158ada13998c79479ad0feaa93e2` |
| bootctrl | B active, A demoted (`0e 00 01 00 00 0f 00 01 00 00` seen) |

Consequences:

- A failed A-slot boot destroys the custom firmware on that device. Anything
  staged only in p25/p26 is gone after the fallback and must be re-flown.
- Therefore a restore must write **p26 as well as p25** in the same raw-shell
  session; restoring only the boot image produces the kernel panic
  `Requested init /init failed (error -2)` because p26 now holds a vendor rootfs
  that has no `/init`.
- The opposite mistake is just as expensive and much quieter (measured
  2026-11-13): restoring **only p26** leaves the stock boot image in p25, so LK
  boots the vendor kernel against our rootfs. It does not panic - it comes up
  looking like a broken image, because that kernel has no devtmpfs: empty /dev,
  no /data, busybox init failing to open `ttyS0` from our inittab and `v5super`
  respawning on a `bind()` that cannot succeed. The cmdline is the tell
  (`init=/etc/preinit` next to our `root=`), and `uname -r` in a trapped shell
  settles it: 5.15.x is the vendor kernel, 6.18.44-v5 is ours. The behaviour of
  a fallback is owned by
  [board-facts](../reference/board-facts.md) section 2; this runbook only says
  what to write. The writer and its exact trigger are now identified (the
  vendor rootfs's `S99zmtk_boot_done`, which mirrors every B partition over
  its A twin when slot A's retry counter overflows):
  [ab-slot-vendor-overwrite](../investigations/ab-slot-vendor-overwrite.md).
- Verify the outcome by hashing both partitions, not just the one you wrote.

### 11.1 What a fallback costs, measured 2026-11-13

`TRY_A` is incremented by LK on **every** A boot and cleared only by
`S98v5boot` after `rcS` completed
([ADR-0014](../adr/0014-boot-success-handshake.md)). A cell that hangs or panics
never finishes `rcS`, so a failure loop spends the budget at one per reset; at
4 LK boots slot B starts and the fallback rewrites both A partitions. Two
sessions in the same round caught the transition: the 23:34 UTC one ran
`6.18.44-v5` (slot A, our p25), the 23:39 one ran `5.15.134` with
`root=/dev/mmcblk0p39` (slot B, vendor). Nothing between them touched p25/p26 -
the counter did it. A risky cell therefore needs the trap armed **before** the
reboot that starts it, and it is abandoned after the second failed boot, not the
fourth.

### 11.2 In a slot-B shell `p25`/`p26` may not open

Measured in the 23:39 session: `mknod` on `179:25` and `179:26` succeeds,
`/proc/partitions` lists both, and reading either answers
`No such device or address`, while `179:46` (`/data`) mounts normally. The
whole-disk node (`179:0`) **does** open, so a restore can go through
`bs=512 seek=<start LBA>`. Take the start sector and the name from sysfs, not
from a GPT parse: that shell has `dd`, `mknod`, `md5sum`, `cmp`, `head` and
`printf` but **no `od`** (and no `hexdump`, no `sha256sum`), so

```sh
cat /sys/block/mmcblk0/mmcblk0p26/start
grep PARTNAME /sys/block/mmcblk0/mmcblk0p26/uevent
```

is the readable pair. Gate on the **name** (`boot_a` / `rootfs_a`) before
writing anything, because a readback hash only proves the write landed where you
aimed it, not that you aimed at the right partition.

Known-good A-slot pair for `v5.0.0-alpha.7`:

| Partition | Image | SHA-256 |
|---|---|---|
| p26 | `/data/v5/update/rootfs-v5.0.0-alpha.7-final.squashfs` (5,967,872 B) | `04d4f858ed14185e85c402d2d366058c7b12e8bd49b4efc5e9f1d0f54ae7ed1e` |
| p25 | `/data/v5/update/boot-v5-signed.img` (32 MiB) | `f89eae670874bda9d332dcdc77410b0d1c648b354d9a92eacda9e581201f69d8` |
| bootctrl | p1[2060..2069] | `0f 00 01 00 00 0e 00 01 00 00` |

## 12. Software reset over the console: SysRq

A box whose userspace has no shell, no working network login and no supervisor
can still be reset from the serial line **if the kernel answers SysRq**: a
BREAK on the UART is the SysRq trigger when `CONFIG_MAGIC_SYSRQ_SERIAL` is
set, `b` is the emergency reboot, and `h` prints the key list - so `h` is the
probe, and a silent `h` means the path is dead, not that the break was missed.

The tools carry it as one switch:

```
python tools/devkit/lk_write.py --reset sysrq ...     # or lk_flash.py --reset sysrq
```

`lk_console.Console.send_break()` asserts BREAK, `sysrq(key)` follows it with one
printable byte (the key is validated by `check_sysrq_key`), and
`reset()` is the reboot. Without `--reset` both tools keep waiting for a
power cycle (runbook), which stays the default: an unattended
reset is a state change, and the operator notice rule in
[AGENTS.md](../../AGENTS.md) section 6 applies to it exactly as it does to a
power cycle.

**Measured 2026-11-14:** the path works only on a kernel that answers it. The
vendor `5.15.134` kernel prints `^@h` and nothing else - the break arrives at the
line discipline as a NUL, which means the UART driver never claimed it - so a box
sitting in the vendor slot B cannot be operated this way, and that has not
changed.

**Measured 2026-11-25, on g18:** the V5 kernel does answer. A 300 ms break
followed by `h` printed the full `sysrq: HELP :` list on COM6
(`serial_cmd.py --break-ms 300 --break-key h`), so `MAGIC_SYSRQ_SERIAL` is built
in and the emergency path exists on slot A. Until g18 it did not: the symbol was
unset in [base-6.18.44.config](../../configs/kernel/base-6.18.44.config) and in
the kernel slot A ran, and the sentence this page carried since 11-14, "our base
`6.18` keeps the symbol", was wrong
([kernel-config-audit](../investigations/kernel-config-audit-2026-11-24.md)).
What that buys: `s` (sync), `t` (task states), `w` (blocked tasks), `l` (all-CPU
backtrace) and `b` (reboot) from a box whose network is gone - `sysrq` is still
masked to `0x1` by default, so the dangerous ones stay off unless a human writes
the mask first.
