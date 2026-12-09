# Working from the vendor slot (slot B, vendor forensics only)

> **Scope note (2026-12-02, [ADR-0050](../adr/0050-dual-v5-ab-slots.md)):**
> Since `alpha.42`, Slot B (`p38`/`p39`) runs a **symmetric Golden V5 image**
> by default rather than stock vendor firmware, and live slot switching is handled
> by [`v5slot`](../../rootfs/usr/sbin/v5slot) over SSH. This runbook now applies
> **only when temporarily flashing and booting the archived stock vendor backup**
> for vendor forensics (`v5slot write-inactive --allow-vendor-forensics`).

> Historical baseline below (measured on stock Slot B, 2026-11-11/12): when the device falls back to stock vendor Slot B, the usual V5 channels are absent. This page records what is available and how to return.

## 1. What is not available

| Channel | State on the vendor slot | Consequence |
|---|---|---|
| serial console shell | kernel logs only, **no getty** | typing gets you nothing; there is no login prompt |
| SSH | dropbear may run but the LAN port is not configured the way we expect | do not plan on it |
| ADB | no USB ADB device appears on the host | not a recovery path |
| vendor rootfs | read-only squashfs, `/dev` read-only, no `od`, no `reboot` | `dd ... | od` fails, `reboot` prints "Failed to execute" |

## 2. What is available: the LK console

`tools/devkit/lk_console.py` is the only supported entry. It traps LK with a
Ctrl-C barrage and injects `init=/bin/sh`:

```sh
# trap, inject a shell, mount p46 at /mnt/data, run a command list
python tools/devkit/lk_console.py --cmdlist _local/work/recover.cmds --trap-timeout 900
```

Cycle the device when the tool prints
`arm Ctrl-C trap; power-cycle the device now` - from the socket, not by hand
(power-cycle). Measured 2026-11-12: if the device is still on
slot A, a **soft `ssh reboot` lands in the trap** - no power cycle needed on the
outbound leg. Only the return leg (no shell on the vendor slot) needs one.

### What a healthy vendor boot looks like (measured 2026-11-12)

The full vendor userspace comes up (procd, IGMP/MLD, adbd, uplink daemons)
and then the console goes **quiet** - a healthy vendor boot prints almost
nothing after userspace settles. The 2026-11-11 exception storm (a CCCI
burst every few seconds) is what a *broken* modem looks like from outside.
Passive-capture proof of health that needs no shell: a successful `ntpdate`
against an internet server (the only uplink is the modem) and an `AT
response: OK` round-trip. The first ~17 s of vendor kernel log are easily
lost in the gap between one tool releasing the port and the capture
opening it - arm the capture before the reboot command when early
`md_state` lines matter.

### Rules that were paid for in this incident

1. **One session, start to finish.** A PID-1 `/bin/sh` reads EOF when the
   serial port closes and the kernel panics - that is the vendor kernel
   (2026-11-12). **The V5 kernel does the opposite:** on 2026-12-03 a raw
   shell on slot A stayed alive and silent for six hours after the PC closed
   COM6 - no panic, no crash record, only the power LED - until a power cycle
   ((local workstation capture)).
   So closing the port is never an ending either way: a tool that leaves a
   raw-shell session reboots the box itself and waits for the boot
   (`rawshell.reboot_session`, the round-trip tools' exit path). Splitting
   the work into separate tool invocations still loses the shell every time;
   put everything in one `--cmdlist`.
2. **The prompt only appears after input.** `init=/bin/sh` prints nothing
   until someone types; a readiness probe that only listens never sees it.
   `lk_console.py` now pokes the shell with `echo SHELL_PROBE_$((40+2))` and
   accepts the echoed `SHELL_PROBE_OK`.
3. **`/dev` is read-only on the vendor rootfs.** `mknod /dev/...` fails with
   EROFS, and so does `mount -t tmpfs tmpfs /dev`. Mount a tmpfs on `/mnt`
   (it exists), build the nodes there and use those paths:

   ```sh
   mount -t tmpfs tmpfs /mnt; mkdir -p /mnt/dev /mnt/data
   for d in mmcblk0p1 mmcblk0p25 mmcblk0p26 mmcblk0p46; do
       set -- $(awk -v n=$d '$4==n{print $1, $2}' /proc/partitions)
       mknod /mnt/dev/$d b $1 $2
   done
   mount -t ext4 /mnt/dev/mmcblk0p46 /mnt/data
   ```

4. **`/dev/null` does not exist**, so every `2>/dev/null` prints
   `can't create /dev/null: Read-only file system`. It is noise, not a
   failure; do not chase it.
5. **Silence the console** with `dmesg -n 1` before running commands: the
   CCCI driver prints a burst every few seconds and the UART drops input
   (`ttyS: input overrun`).
6. **Keep raw-shell lines short - under ~500 characters.** Measured
   2026-11-12: two ~600-character cmdlist lines lost their tail bytes to
   serial input overrun on the vendor console and left the shell at a `>`
   continuation prompt; the commands never ran. Split long logic into
   short lines (variables persist between lines in the one shell) and
   verify every step by echoed marker.
7. **State byte windows, not block counts.** `49 x 262144` is `12845056`,
   not `12849152` - a window that "looked right" in blocks cost a false
   alarm and a wasted halt on 2026-11-12. `dd bs=N count=M` reads
   `N x M` bytes, exactly.
8. **Verify images before and after writing.** The command list in
   `_local/work/recover3.cmds` is the template: compute the source md5,
   write, read the same byte count back, compare, and only then touch `p1`.
9. **Feed every encoder through a pipe.** The RP0103 rootfs has OpenSSL 3:
   `openssl base64 FILE` prints only `base64: Use -help for summary.` and
   encodes nothing, and the busybox there (`v1.36.1`) has no `base64`
   applet; `cat FILE | openssl base64` works. And with the echo off, the
   prompt shares its line with the first word a command prints
   (`~ # B64START`), so a marker is read by the end of its line. Measured
   2026-12-03 ((local workstation capture)).

## 3. Which slot am I on, and why does A look broken?

- `kcmdline print` in the LK console shows the cmdline LK is about to use;
  look for `bootslot=a|b`.
- In Linux, `uname -r` is decisive: `6.18.44-v5` is ours, `5.15.134` is the
  vendor kernel.
- **A `bootslot=a` boot that prints the vendor kernel means p25 has been
  replaced** - see
  [ab-slot-vendor-overwrite](../investigations/ab-slot-vendor-overwrite.md).
  Check p25 against
  `_local/flash-state.tsv` before concluding that an image
  is bad (full-image md5 over the image length, not a hand-copied prefix):

  ```sh
  dd if=/mnt/mmcblk0p25 bs=1048576 count=32 | md5sum
  ```

## 4. Restoring slot A

1. **Never write A blind.** A vendor-slot boot may have reverted p25/p26
   ([ab-slot-vendor-overwrite](../investigations/ab-slot-vendor-overwrite.md));
   the measured 2026-11-12 *explicit* B-active boot did not, but the writer
   is unidentified, so the check is mandatory anyway. The gate lives in the
   tool, not the operator: `lk_bootctrl.py` refuses `--slot a --yes` unless
   p25 and p26 hash-match the expectations in
   `_local/flash-state.tsv`, the single source of truth for
   what slot A holds ([ADR-0015](../adr/0015-image-provenance.md)).
2. `python tools/devkit/lk_bootctrl.py --slot a --yes`: power cycle at the
   trap prompt, from the socket (power-cycle) - the vendor
   slot has no shell to soft-reboot from - then the tool verifies both images,
   writes the ten bytes, reads them back and reboots only on a match.
   Restore sources on `/data`: `boot-g5-alpha12.img` (md5 `dd5df666…`,
   verified 2026-11-12) and the newest `rootfs-alpha.16.dev.N.sq`; whatever
   gets flashed must land in flash-state.tsv in the same change.

### 4.1 The measured restore (2026-11-14): two gated sessions, no power cycle

Measured end to end on round twenty-nine, starting from a box that had already
fallen back and was sitting **idle in the raw shell** - `init=/bin/sh` on the
vendor slot-B kernel, no `/dev`, no `/data` mounted. A silent console is not a
dead box: 20 s of read-only listening gave 0 bytes, and a bare `echo` answered
`~ #`. `uname -r` (`5.15.134`) and `/proc/cmdline` (`init=/etc/preinit`,
`bootslot=b`, our appended `init=/bin/sh`) identify the state before touching
anything.

```sh
# 1. images first, one session, gates on the device (p26 before p25)
MSYS_NO_PATHCONV=1 python tools/devkit/lk_flash.py --yes --resume \
    --part p26=/data/v5/rootfs-alpha.18.sq --sum p26=md5:77793701141215a660e51dfcb0b1162f \
    --part p25=/data/v5/boot-g6.img        --sum p25=md5:3851a537cc664253b435f541c9b2f987

# 2. the flag second, through the tool that owns it: it re-hashes both
#    partitions against flash-state.tsv, writes ten bytes at p1:2060, reads
#    back, and only then restarts - `echo b > /proc/sysrq-trigger`, software
python tools/devkit/lk_bootctrl.py --slot a --yes --resume --flash-state flash-state.tsv
```

Both sessions run against the **live** shell (`--resume`), so this restore needed
no power cycle and no operator: the exit is the sysrq restart. Verify with what
the tools print, not with what they were asked to do - `ALL OK` from the plan,
`image p25: OK` / `image p26: OK` and a matching `after:` line from the flag
tool - then confirm the boot: `bootdone: TRY_A cleared (was 01), slot A`,
`uname -r` = `6.18.44-v5`, a DHCP lease on the LAN and `mdboot.ready=1 md1=4`
in `/data/v5/logs/v5mdboot.log`. Evidence:
(local workstation capture).

Two failure modes of the tooling surface here, both fixed in that session and
worth knowing when reading older transcripts: `lk_bootctrl` used to mount a
fresh tmpfs on `/mnt` once per node, so the p1 node of the first call was
buried and the flag write landed in a regular file (the eMMC did not change
while the write "succeeded"), and its read-back assumed `hexdump -C`, which the
vendor shell may not carry. It now mounts once, proves `[ -b ]` before and after
the write, and falls back to an md5 over the same ten bytes.
3. The A slot only counts as recovered when `uname -r` says `6.18.44-v5`
   **and** the LAN comes back. With an alpha.12-or-older boot image the 1G
   port has no SGMII fix - SSH comes up on the **2.5G top port** only.

## 5. Known limits of the recovery path

- `lk_flash.py` uploads a plan, not an image: the image must already be on
  `/data`. A wiped `/data` means flashing from Linux, not from LK.
- The raw shell has no `reboot`; the exit is a `sync` plus a power cycle (or
  `echo b > /proc/sysrq-trigger` when `/proc` is mounted).
- LK's console loop is left by `repeat 2000 heap alloc 65536`; if a command
  list fails early, the device stays in LK until the next power cycle.
