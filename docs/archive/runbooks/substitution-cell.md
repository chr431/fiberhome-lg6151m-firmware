# Running a substitution cell on a booted device
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/runbooks/substitution-cell.md`; see [what `docs/archive/` means](../README.md).

> The procedure behind [protocol](../reference/substitution-protocol.md) section 3,
> last bullet: a cell that can kill the kernel runs from a boot that already
> reached the acceptance probe, never from the boot chain. Written after round
> thirty, where the other way cost four watchdog resets, the boot log, and slot A
> ([round thirty](../../investigations/ccci-rpcd-fsd.md)).

A cell is one boot's worth of evidence for one swapped column
([matrix](../reference/substitution-protocol.md#3-the-matrix)). This runbook is
only the mechanics; what to measure, and what makes two cells comparable, are the
protocol's.

## 1. Preconditions

| Condition | Check |
|---|---|
| The device booted slot A and the network is up | `cat /etc/v5-release`, `ip -4 addr show br-lan` |
| The control is the running default | `for p in /proc/[0-9]*; do readlink $p/exe; done \| sort -u` names the vendor binaries |
| `md1:4` and a bearer are reachable **now** | `cat /sys/kernel/ccci/boot`, `ip -4 addr show wwan0` |
| The staged binary's hash is recorded | `sha256sum /data/v5/bin/<name>` |
| The device lock is held | `_local/device.lock` names this session |

The third row is the whole point of this runbook. A cell started from a device
that has not already reached `md1:4` cannot tell "the cell broke it" from "it was
already broken", and it spends a slot when it fails.

## 2. Record the pre-state

One block into `_local/evidence/<date>-substitution-<cell>/pre-state.txt`:

```
cat /etc/v5-release
cat /data/v5/etc/modem.env
for p in /proc/[0-9]*; do readlink $p/exe; done | sort -u
cat /sys/kernel/ccci/boot
ip -4 addr show br-lan; ip -4 addr show wwan0; ip route show default
sha256sum /data/v5/bin/v5mdfs /data/v5/bin/v5rpcd /usr/sbin/v5mdfs /usr/sbin/v5rpcd
cat /data/v5/run/cell-attempts 2>/dev/null || echo 'no cell attempts'
```

## 3. Stage the binary

The image is the promotion path; a cell runs from `/data`, so the image needs no
rebuild and a bad cell costs a reboot. Copy the cross-built binary and verify it
on the device - a cell measured against a different build is not the cell that
was replayed:

```
python3 tools/devkit/devput.py --host 192.168.9.1 --path /data/v5/bin/v5mdfs \
    --file _local/build/p1/bin/v5mdfs          # >1 MiB: the console is 3 KiB/s
ssh -i _local/keys/v5-agent-ed25519 root@192.168.9.1 \
    'sha256sum /data/v5/bin/v5mdfs'
```

The hash must equal the one the replay and the hold name
(`_local/evidence/<date>-.../notes.md`). A size is not an identity.

## 4. Set the knobs, one role only

[v5modem-up.sh](../../../src/lg6151m-modem/lg6151m-modem-up.sh) reads
`/data/v5/etc/modem.env` first. For T3 (the file service alone, the RPC daemon
left vendor):

```
# /data/v5/etc/modem.env
V5_MDFS_IMPL=v5
V5_MDFS_ARGS=--serve
```

**`--serve` is not optional and not implied.** Without it `v5mdfs` decodes
frames, stays healthy and answers nothing - the daemon logs it as a warning at
start (`started without --serve`) and the modem gets no file service at all.
That is the failure that cost the night of 2026-11-13.

Every other role must be absent or `vendor`: anything that is not exactly `v5`
means vendor, so a typo falls back to the measured pair.

**Only a cell spends an attempt.** The guard names the pair the image ships
(`SHIPPED_RPCD`/`SHIPPED_MDFS`) and the directory it ships them in
(`IMAGE_BIN`), and arms only when a role's *selection* differs from that pair -
another implementation, or the same implementation out of a staged binary.
Both halves are compared because the promotion runbook stages its build under
`/data` while the role name still reads `v5`, and that is the case the guard is
really for. So the shipped pair costs nothing, a `vendor`+`vendor` selection is
not an experiment, and a spent cell reverts **to** the shipped pair and its
binaries instead of retiring a role a promotion proved. Two properties of that
rule are worth knowing before you rely on it. `IMAGE_BIN` is fixed **before**
`/data/v5/etc/modem.env` is sourced, so an env file can move every other knob
but not what counts as "the image's own binary" - otherwise a file under
`/data` would decide its own judgment. And the binary half of the rule only
arms where the image **carries** a copy under `IMAGE_BIN`: on a rootfs that has
none, arming would revert the boot to a path that does not exist and the alive
check would hand the role to the vendor binary on every second boot, so that
case is left alone - a dev image run out of `/data` is not a cell under this
rule. Clear the counter before a live swap anyway (section 5): the swap re-runs
the same script, so an attempt left over from an earlier cell would make this
one the second attempt and revert it before it is read.

## 5. Swap it in without a reboot

The script starts each role only if its name is not already running, so a live
swap stops the chain first. Order matters: the daemons go before the bootstrap,
because `v5mdboot` owns `/dev/ccci_monitor` and releasing it is what stops the
modem - the next run starts it again from `DO_START_MD`.

```
for n in v5mdfs ccci_fsd v5rpcd ccci_rpcd_com; do
    for p in $(pidof $n 2>/dev/null); do kill $p; done
done
for p in $(pidof v5mdboot 2>/dev/null); do kill $p; done
sleep 2
rm -f /data/v5/run/cell-attempts        # a live swap is not a boot attempt
/etc/rc.d/S30modem                     # re-runs v5modem-up.sh, 120 s budget
```

**Verified on hardware, 2026-11-14** (three control runs and a cell, E35 in
[the investigation](../../investigations/ccci-rpcd-fsd.md)): the modem is back at
`md1:4` four seconds after the script starts and the bearer lands about ten
seconds later. Four things the first execution added:

- **`kill` may not be enough.** A daemon waiting in `wait_for_ready` ignores
  SIGTERM for up to its timeout, and the next run then says `v5mdfs already
  running` and measures the old process. Follow SIGTERM with `kill -9` and
  check `pidof` is empty before the swap - attempt 3 of that session measured
  nothing for exactly this reason.
- **Use the staged script, not the image's.** `S30modem` runs
  `/usr/sbin/v5modem-up.sh`, which is whatever the image was built from; if the
  image predates the role knobs, run the staged copy directly with `V5_MDFS`
  pointing at the staged daemon:
  `V5_MDFS=/data/v5/bin/v5mdfs /data/v5/bin/v5modem-up.sh`.
- **Reboot between attempts.** A swap whose cell does not reach `md1:4` leaves
  the FSM unable to accept a start: the console shows `command 1 is appended 0`
  and never the `md_state change from 7 to 1` that follows it on a healthy
  start. Every later swap on that boot stalls the same way, whoever's daemon is
  in place, so a second attempt without a reboot measures the wedge instead of
  the cell.
- **A failed swap can reset the device.** One attempt lost SSH two seconds after
  `v5mdboot` started and the board came back on its own 35 s later; the LAN is
  independent of the modem, so an SSH session that dies there is a reset, not a
  network fault. A console capture taken across the attempt (`serial_cmd.py
  --capture 120`) is what shows which one happened.

## 6. The gate, before any hold

```
cat /sys/kernel/ccci/boot                       # expect md1:4
grep -E 'roles:|ident |CMPT|FAIL|WARNING' /data/v5/logs/modem-up.log | tail -20
tail -20 /data/v5/logs/v5mdfs.log               # asks answered, no 'op unknown'
ip -4 addr show wwan0; ping -c 3 8.8.8.8
```

A cell that does not reach `md1:4` here has **failed**, and the next action is
the measured pair (delete the two knobs, repeat section 5), not another try at
the same cell: a retry without a change is a measurement repeated with a
variable added.

## 7. The hold

Part 3 of the proof is a duration, not a boot
([protocol](../reference/substitution-protocol.md) section 2 part 3): 20 samples
60 s apart, gathered from the host because the image has no python.

```
python3 tools/devkit/cell_hold.py --ssh root@192.168.9.1 \
    --samples 20 --interval 60 \
    --role v5mdfs=/data/v5/bin/v5mdfs --role v5rpcd=/usr/sbin/v5rpcd \
    --log /data/v5/logs/v5mdfs.log --log /data/v5/logs/modem-up.log \
    --dmesg --out _local/evidence/<date>-substitution-<cell>/hold.tsv
```

**The `--role` lines are not decoration.** A role is matched by the exact path
its process was started from, and the defaults name `/usr/sbin/v5mdfs` and
`/usr/sbin/v5rpcd` - the image's paths. A cell runs its file service from the
staged copy, `/data/v5/bin/v5mdfs`, so without the override the hold reports the
role as dead and the verdict fails a cell that is holding. Take each role's path
from the process that is running it, not from this page:

    for p in /proc/[0-9]*; do readlink "$p/exe"; done | sort -u | grep -E 'v5mdfs|v5rpcd|ccci_'

**Record the kernel's side too, when the cell is about state.** `--watch PATH`
(repeatable) copies a state node with every sample and names it in the record:
`/sys/kernel/ccci/md_chn` holds the driver's last ~1 KiB of channel events -
port opens and closes with per-port `drop` and `usagecnt` counters - and
`/dev/ccci_md1_sta` is a queue of 56-byte status records whose read blocks, so
each read is bounded at `--watch-timeout` (2 s by default, and it must be
positive: coreutils reads `timeout 0` as "no limit", so the tool refuses a
zero instead of blocking the sample). **A queue is a drain, not a look.** The
records one sample takes are records the next reader of that node does not get,
so a hold that watches `/dev/ccci_md1_sta` measures a subject it has changed:
the right instrument when the records *are* the question (round fifty-two asked
what the kernel handed out just before the reset) and the wrong one as a
liveness probe for a boot whose own reader needs them. A state node costs its
subject nothing. The copies land
under `--watch-dir` (`/data/v5/run/cell-hold-watch` on the device) and *are*
the record; the TSV only names them (`READ <index> <bytes> <sha8>`). A hold
that watches nothing measures the daemon's log, which is the side a branch is
usually already proved not to be on. Those copies are a write under
`/data`, so a watched hold over ssh takes
[the device lock](../../access.md) (section 5) for its whole length and
refreshes it with every sample: a hold outlives the staleness window of
the lock, and a lock that goes stale mid-hold invites a takeover in the
middle of a measurement.

The verdict line in that file is the cell's result. A hold that is not in the
file did not happen.

## 8. Capturing what the cells must all share

[Protocol](../reference/substitution-protocol.md) section 4 requires the same four
channels in every cell: the console, the daemon logs, `md1` over time, and the
acceptance probe. The console is
[serial_cmd](../../../tools/devkit/serial_cmd.py) - never a new script - and the
`md1` series is what `cell_hold --samples` already writes.

## 9. Leaving the device

A cell that is over leaves the measured pair running unless the next cell starts
immediately: delete the two knobs from `/data/v5/etc/modem.env` and repeat
section 5, so the device is not left on an unproved component with nobody
watching it. A cell that held is not a promotion - that is
[the promotion runbook](substitution-promotion.md), and it starts from a boot
that came up on the vendor pair.
