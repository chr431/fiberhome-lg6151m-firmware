# V5 Access Contract

> This document records access facts and boundaries. It contains no credentials.

## 1. Channels

| Channel | Role | Available | Limits |
|---|---|---|---|
| Serial console | fallback console; LK, early boot, initramfs, panic | disaster recovery; one owner at a time | 921600 8N1; slow; may go deaf late in a long session |
| SSH | normal development/deploy/test | after V5 network (`br-lan` `192.168.9.1` or `usb0` OOB `169.254.9.1`) and `dropbear.svc` are up | key-only: operator public keys placed at `/data/v5/etc/authorized_keys` (or injected locally for dev builds); private halves never in git |
| PC-to-device push | images and large files into `/data` | booted V5, LAN or `usb0` up | [`push.py`](../tools/devkit/push.py) over SSH (`--host 169.254.9.1` for `usb0`; digest on both ends). Since [ADR-0029](archive/adr/0029-cleartext-redirect.md) port 80 belongs to the GUI's redirect, so `devput.py` (device-side `nc`) is legacy: it refuses a box whose 80 answers HTTP rather than kicking a listener |
| Ethernet + HTTP depot | images and large files | LK raw shell (the round trip's image transfer and its probe: [runbook](runbooks/stock-v5-round-trip.md)) | the PC end is [`depot.py`](../tools/devkit/depot.py) (GET/HEAD, a length- and digest-gated PUT, nothing else); the box pulls with the vendor `curl` or `wget` and verifies the digest itself; what the box can reach of the PC is the PC's firewall to allow |
| ADB (optional) | normal-state shell/file/logcat | only with USB gadget + adbd + authorized key | not a boot/recovery path; default off; prod image must not contain adbd/keys |

### Hardware prerequisite: UART header

The stock LG6151M exposes no external serial port. Initial Stock → V5 installation (`v5trip.py to-v5`) and disaster recovery when both slots are unreachable require opening the chassis and soldering a 4-pin header onto the reserved UART pads on the underside of the mainboard. Once V5 is installed, routine OTA updates (`deploy.py`) and V5 → stock return (`v5trip.py to-stock`) require no serial access.

- **Location & pinout**: on the underside of the mainboard, beside the `RESET` button, `USB-C` port, and `SIM` slot. Looking from the side with the `SIM` slot and `USB-C` port, the four pads from left to right are:
  1. `GND`
  2. `RX` (connect to USB-TTL adapter `TX`)
  3. `TX` (connect to USB-TTL adapter `RX`)
  4. `VCC` (`3.3V` — leave disconnected while the router is powered by its DC adapter)
- **Serial settings**: `3.3V` TTL logic level, `921600 8N1`.

![LG6151M UART header wiring reference](assets/uart-header-wiring.jpg)

**The SSH port is one fact, and `S40ssh` owns it.** An operator may move it
with `port=` in `/data/v5/etc/ssh.conf` (`wait=` and `ifaces=` are read there
too; no shell is evaluated). `S40ssh` serves that port and publishes it in
`/run/v5/ssh.port`, and the two probes that must find dropbear read the file
on every cycle: `v5wdog`'s liveness probe and `v5probe`'s `ssh.banner`. Until
2026-12-02 both were fixed to 22, so a box on another port answered SSH where
nobody looked: `ssh.banner` read down and restarted dropbear, and the
watchdog reset the box about three minutes into every boot
([the audit](investigations/ab-slot-serial-free-audit-2026-12-02.md),
finding 5).

The PC's wired NIC is **DHCP by default**: `dnsmasq` is the `br-lan` pool's
server, so a wired NIC that takes a lease needs no host-side configuration at
all. The pool, the leases and the gateway are one tracked model,
[configs/net/dhcp.json](../configs/net/dhcp.json), rendered by `v5dhcp`;
before `alpha.27.dev.5` the server was BusyBox `udhcpd`, and the measurement
below comes from that era. Measured 2026-11-13: the lease comes back as
`192.168.9.156/24` with both resolvers, and it survives a device reboot
because the lease file lives on `/data` ([split
record](investigations/wired-lan-wan-split.md)). The address the box holds on
that bridge, and every other address the surface binds to, are in
[the port surface](reference/port-surface.md).

A static `192.168.9.250/24` is a **temporary diagnostic** for the windows where
DHCP cannot work - before the image's DHCP server exists, or while separating a
wire fault from a server fault. Set it from an **elevated** shell and put the
NIC back on DHCP afterwards:

    Get-NetAdapter                                    # the wired Realtek, by ifIndex
    New-NetIPAddress -InterfaceIndex N -IPAddress 192.168.9.250 -PrefixLength 24
    netsh interface ip set address N dhcp             # back to the default

A non-elevated shell answers `New-NetIPAddress: Access is denied.`, which is the
signal to ask the operator rather than to look for another path.

Two host-side failures look identical from an SSH timeout, and the serial
console separates them: `169.254.x` on the NIC means no DHCP answer arrived,
while a plumbed address that cannot ping means the wire or the device's port.
Check the device side of the wire before touching the host -
`cat /sys/class/net/eth0/carrier` over the console says whether the cable is in
at all (measured 2026-11-13: carrier `0` on the device while the PC's NIC still
reported `1 Gbps connected`).

### What the console can carry (2026-11-18)

The serial path is the fallback when SSH dies, and it now carries a whole
image. Measured on the g16 boot image (kernel `6.18.44-v5 #29`):

- a 256 KiB chunk in one attempt at **20.8 KiB/s**, sha256 equal on both ends;
- the full 15,994,880 B `rootfs-5.0.0-alpha.30.squashfs` in **485 s = 33 KiB/s**,
  sha256 equal on both ends.

Getting there took three changes, each of which had been winning alone:

1. **The cmdline had to give the console back.** The MT6990 driver printed
   several `[ccci1/dpmaif]` lines a second and nothing at runtime stopped it:
   `/proc/sys/kernel/printk` is defeated by `ignore_loglevel` in
   `chosen/bootargs` (measured: console loglevel `1`, spam unchanged), and
   `mtk_printk_ctrl` has no sysfs node, only a boot parameter. The fix was a
   p25 rebuild with `loglevel=4` and no `ignore_loglevel` - see
   [boot-image-signing](reference/boot-image-signing.md) for the signing step
   that a p25 rebuild needs. `dmesg` still holds everything; only the console
   went quiet.
2. **The reader must be one foreground process ended by EOF.** Two readers split
   the stream (the kernel gives each character to whichever reads first), and a
   `head -n` reader that is hungry eats the next command - measured: five retries
   in a row swallowed whole. [serial_put](../tools/devkit/serial_put.py) now runs
   `cat > stage.b64` in the foreground, blasts, and ends it with `^D`, which
   cannot occur in the base64 alphabet.
3. **A leftover reader has to be cleared before a retry.** The tool sends
   `^C` and `pkill -f 'cat >'` first; without it one lost attempt poisons the
   rest of the session.

What the console still cannot do: a byte-exact 32 MiB p25 image in a reasonable
time (that is 16 minutes at 33 KiB/s, and an interrupted transfer restarts its
chunk), so **p25 goes on over TCP** - [push.py](../tools/devkit/push.py) stages
it on `/data` over key-only SSH (measured 0.77 MiB/s through its paramiko
transport, 3.0 MiB/s through the system `ssh` binary; the retired `nc` path on
port 80 was ~68 MiB/s but had no credential, ADR-0029) and
[serial_flash](../tools/devkit/serial_flash.py) `--staged` writes and verifies
the partition. The console path is for the case where TCP is gone and the image
is *needed*, and it works: 8 minutes for a rootfs.

## 2. Facts inherited from V4

- V4's `deploy.py` and `lgssh.py` use password authentication and do not support key-only.
  No V5 tool has a password path (section 4).
- dropbear has no SFTP.
- `lgssh.py` is a text channel. It must not be used to pull binary files; use device-side `openssl base64` plus md5, or the V5 binary-safe transport.
- `serial_server.py` can become a zombie holding the serial port. Check ring mtime and `PING`/`STATE` before use; release with TCP `QUIT` if needed.
- A long foreground serial command can eat the first characters of the next command. Send short commands, prefix two spaces, and background long operations.

## 3. Credentials

- Credentials live in `_local/` or environment variables; never in git, docs, logs, or chat.
- The V5 repository does not contain `device_local.py`, SSH private keys, baked SSH login public keys, passwords, or tokens. Release/OTA verification public keys are trust roots and are tracked.
- A local workstation SSH key (e.g. `_local/keys/v5-agent-ed25519`) may be used by `push.py --key`.
  Neither `rootfs/etc/dropbear/authorized_keys` nor `rootfs/root/.ssh/authorized_keys`
  carries baked SSH keys in git: operators place their own keys at
  `/data/v5/etc/authorized_keys` (or via the GUI **SSH access** page), and
  [v5ssh-keys](../rootfs/usr/sbin/v5ssh-keys) (called by `S40ssh`) mounts a
  tmpfs over `/etc/dropbear` and root's `~/.ssh` and stages it into both before
  dropbear starts. For local `dev` builds, keys may be injected locally before
  packing; `prod` builds always strip both files (ADR-0058).
  Losing a device login key costs one flash or serial edit, not access: the
  console is independent of SSH.
- CI has no device credentials and never connects to a device.

## 4. Key-only migration (P6.5a)

Required work:

1. Key-only authentication in the V5 transport, with no password path: `tools/devkit/push.py`
   authenticates with the agent key of section 3 (`--key PATH`) and refuses without one - no
   credential environment variable, no secrets module, and no retry with a password after a
   refused key (`tests/unit/test_push.py`). The device side is key-only already (section 1).
2. Pin the device host key; fail closed on mismatch.
3. Add a binary-safe file transfer path with SHA-256 and atomic rename.
4. Keep an audit log of connect/write/read operations without credential values.
5. Prod profile: password auth disabled; ADB absent.

Status, 2026-11-22: items 1-4 are done. Key-only in the transport, the host-key
pin in `push.py` fails closed, and the upload path hashes both ends and renames
atomically. Item 4 - the audit log - is one append-only row per push in
`_local/evidence/audit/push.tsv`: timestamp, host, user, local and remote path,
bytes, sha256, the events (`connect`, `write`, `read`, `rename`, each with its
attempt) and the outcome. It contains no key, no key path and no credential
value; a write it cannot make is reported on stderr rather than failing the
push. Item 5 holds by construction today (the image has no `adbd` and no
password hash for `toor`), and it is re-checked at every release, not by this
list.

The pin in item 2 is **opt-in** (`LG_HOST_KEY_FP`); without it the channels are
trust-on-first-use against the repository's `_local/known_hosts`. Before
2026-11-21 that was true only of the upload path: `boot_audit`, which also runs
`v5update apply`/`commit`, connected with `StrictHostKeyChecking=no`, and
`soak_poll`/`fsd_bootdiff` carried their own copies of the same option (audit
W9.6). All four now share [sshopts.py](../tools/devkit/sshopts.py): first
contact records the key, and a changed identity refuses.

Until this is complete, V4 tools remain V4-only and must not be copied into V5 as active tools.

## 5. Device lock

Any operation that can change device state must hold `_local/device.lock` (atomic mkdir, owner/time/purpose inside). Release after the session. A lock older than 15 minutes may be taken only after recording why.

The lock is implemented by `tools/devkit/device_lock.py`: `acquire`, `touch`, `release`, `status`, `run -- <command>` (heartbeat while the command runs) and `hold`. A takeover of a stale lock requires `--reason` and is appended to `_local/device.lock.history.log`.

Four consequences of "a lock, not a convention" are enforced by the tool and are what a second session will actually meet: **the same `--owner` name is not the same session** (a second live process under one name is refused, not told ALREADY-OWNED); **release is not by name alone** (releasing a live session's lock needs the token `acquire` printed); **an unreadable lock has unknown age and counts as stale**, so the `--reason` takeover recovers the device instead of BUSY forever; and **a heartbeat that cannot refresh is recorded and reported** rather than dying quietly while the wrapped command keeps writing. The owner's own pid, a dead recorded pid, or a lock past 15 minutes may proceed without a token.

Read-only commands do not need the lock, but a read-only session must still record the device state it observed.

## 6. Write boundaries

- Routine flash write set ([ADR-0050](adr/0050-dual-v5-ab-slots.md)): the **inactive** slot's pair (`p38`/`p39` when booted from A, `p25`/`p26` when booted from B), plus `p1[2060..2069]` via `v5slot` / `v5update`.
- Active rootfs and all B0 partitions are read-only; raw `/dev/mmcblk0` is off-limits.
- bootctrl only through `/dev/mmcblk0p1[2060..2069]`.
- Active `TRY` byte (`2061` on A, `2066` on B) is cleared by `S98v5boot` only after the four-fold rootfs gate passes (and deferred while `pending=trial` is active).
- No write while the device state is unknown.

## 7. ADB decision

ADB is optional and is not on the critical path. If enabled:

- dev profile only, explicit build flag and runtime switch;
- authorized keys only; no root ADB by default;
- prod image assertion: no `adbd`, no `authorized_keys`, no root ADB;
- serial remains the fallback.

Estimated cost if enabled: 8-10 person-days. If SSH (`br-lan` + `usb0`) and symmetric A/B recovery cover operational needs, defer ADB.

## 8. P0 read-only rule (historical note)

During the initial P0 bring-up window, only read-only SSH and passive serial capture were allowed; cold boots, reboots, bootctrl changes, and partition writes waited for the night window.

## 9. Reaching LK without a power cycle

A **soft reboot is enough** when using the LK serial trap (`drill.py` / `lk_flash.py` for disaster recovery). Note that normal deploys use [`deploy.py`](../tools/devkit/deploy.py) over SSH with zero serial involvement; serial LK trapping is retained for disaster recovery when neither slot boots:

    # 1. the PC side waits for LK on COM6 (Ctrl-C trap, plan upload, gates)
    python tools/devkit/lk_flash.py --yes --reboot --trap-timeout 300 \
        --part p26=/data/v5/<image>.squashfs --sum p26=sha256:<hex> \
        --part p25=/data/v5/<boot>.img --sum p25=sha256:<hex> --bootctrl a <SERIAL_PORT>

    # 2. once the tool is listening, reboot from the device
    ssh -i _local/keys/v5-agent-ed25519 root@192.168.9.1 \
        'sync; (sleep 6; reboot) >/dev/null 2>&1 &'

The delay in step 2 is the whole trick: it keeps the SSH call from dying with
the link and leaves the PC tool time to arm. `lk_flash.py` then traps LK with a
Ctrl-C barrage, uploads the plan, runs it on the device behind its own gates
(source size, block node from `/proc/partitions`, read-back SHA-256), writes
bootctrl after the images, and reboots only when every gate passed. `lk_flash.py`
accepts the four A/B slot partitions (`p25`/`p26` or `p38`/`p39`) and refuses B0
and raw disk writes.

A soft reboot cannot rescue a **wedged** box, and it is not what clears LK's
`TRY` byte - that takes a boot that completes `rcS` (and `v5update commit` when
in a trial window). For a wedged box whose hardware watchdog is not running,
physically power-cycle the device while the serial trap (`--trap-timeout`) is
armed, with the same arming order.

What this does not replace: the on-device gates, `--yes`, and the notice rule in
[AGENTS.md](../AGENTS.md) section 6. A failed gate leaves the console open and the
peer V5 slot bootable.
