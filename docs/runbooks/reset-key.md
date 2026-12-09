# Reset key runbook: the press probe, the image, the drill

The decision is [ADR-0043](../adr/0043-reset-key.md). This page is the order
in which the box gets the Reset key, and it is an order: the probe comes
before the image, because the probe is the one reading that settles which pad
the hole is on, and it has to be taken on the image that is there now - the
one that cannot act on a press.

## Scope

Three steps, on the ladder's rungs:

| step | rung | what it proves |
|---|---|---|
| 1. the press probe | 2 - the box as it stands | the hole is on pio 110 (or on the EVB's pio 6), and nothing else |
| 2. the image | 3 - the update chain | generation g19 names the key; `v5keyd` runs; a short press is harmless |
| 3. the drill | a reboot and a removal | ten seconds restore the defaults, and only what the table names |

## Preconditions

- The box is connected and runs `5.0.0-alpha.39.dev.1` or later on `boot-g18`
  (`_local/flash-state.tsv`); the workstation has an address
  from the box's pool (read it first - the [update runbook](update.md)'s first
  check).
- The artifacts exist and their hashes are recorded in
  [VERSIONS.tsv](../../VERSIONS.tsv): `out/release/rootfs-5.0.0-alpha.39.dev.2.squashfs`
  (2faaf4fe...), `_local/build/g19/boot-g19.img` (055ae542...),
  `out/release/update-image/boot-update.img` (d3a191b2...) and
  `out/update-5.0.0-alpha.39.dev.2.v5u` (04d8ebd2..., verify ok), all built
  2026-11-27 from `ec4d616`. `deploy.py --reuse` takes the bundle as it is.
- A hand at the box, and a pin for the hole. Nothing else: the venue's wire
  is not needed for any step.
- The [device lock](../../tools/devkit/device_lock.py) for every step; the
  presses themselves are the operator's.

## Procedure

### 1. The press probe (on the image that is there)

Under the lock, export the vendor's Reset-key line and read it while the
operator presses the hole for about two seconds. On the g18 kernel pio 110 is
nobody's, so the legacy sysfs class can have it; the number is the chip's
base plus the offset (512 + 110 = 622 on the image of 2026-11-26; read the
base, do not trust the number):

```sh
base=$(cat /sys/class/gpio/gpiochip*/base)
echo $((base + 110)) > /sys/class/gpio/export
# read /sys/class/gpio/gpio$((base + 110))/value every 100 ms for 60 s,
# and /dev/input/event0 beside it, while the hole is pressed
echo $((base + 110)) > /sys/class/gpio/unexport
```

| reading | meaning | next |
|---|---|---|
| the line goes 1 - 0 - 1 while the hole is held | **the hole is on pio 110**, as the vendor's table says | step 2 |
| the line stays 1 and `event0` shows a `KEY_RESTART` press | the hole is on the EVB's pio 6 | step 2 all the same: the DT names both pads |
| the box reboots | the hole is on a PMIC pin, a hardware reset | **stop**: no image makes that a software key; nothing was written |
| nothing moves | the hole is not where either source says | stop and read the board |

### 2. The image, through the update chain

The generation is new, so `deploy.py` cannot derive the boot image from
`flash-state.tsv` (it still names g18): name it.

```sh
python tools/devkit/deploy.py \
  --rootfs out/release/rootfs-<version>.squashfs \
  --boot _local/build/g19/boot-g19.img \
  --bar down
```

It is the [update runbook](update.md) from here: two soft reboots, the audit
at the down bar, `v5update commit` on a pass. When the box is back, read
before touching the key:

```sh
v5ctl status                      # v5keyd is present
grep -o '"key\.[a-z]*"[^,}]*' /run/v5/state.json       # stuck 0, presses 0, panel idle
cat /proc/bus/input/devices       # gpio-keys carries KEY_RESTART (408): three buttons now
```

Then the rehearsal, which costs nothing: press for about three seconds. The
panel acknowledges (the wifi lamp and both good columns, one pass),
`key.presses` becomes 1, the log has one line ending "nothing done", and
nothing else changes.

### 3. The drill

1. **Back up what the table removes**, to the workstation and under
   `_local/` (it holds credentials: it is never printed and never committed):
   `/data/v5/{etc,secrets,plugins,dropbear,stats}` and
   `/data/v5/dnsmasq.leases`. Record the digests.
2. **Hold the hole for ten seconds or more.** The panel lights one channel
   per `v5led` pass - a pass is 2 s, and a channel is not a lamp, so a
   tri-colour lamp steps through its colours - then every channel, then the
   box reboots (a soft reboot). Expect about three steps before the full
   panel (2026-11-27). A release before ten seconds returns the panel and
   does nothing.
3. **Read the defaults on the rebooted box**: the boot log has the lines
   `emptied v5/etc (mode 0755)` to `reset done by=key requested=...`;
   `/data/v5/etc`, `secrets`, `plugins`, `dropbear` and `stats` are empty; the
   request marker is gone; `v5update status` still names the committed floor
   (a reset does not touch the chain); the logs and the incident ledger are
   still there.
4. **Put the lab back**: the SSH host key is new, so re-pin
   `_local/known_hosts` from the fingerprint read on the serial console before
   any tool will connect again; reinstall the uplink plugin (the private
   repository's installer); restore from the backup any operator document the
   venue needs. The WiFi passphrases are new random ones: set them from the
   GUI on a cable, or read them over SSH.

### 4. The stuck-key rehearsal

With the box up, keep the hole pressed and reboot it from SSH (a soft
reboot). On the next boot `key.stuck` is 1, both red lamps are lit and the
health plane reads `down` on that row - and nothing fires, however long the
key is held. Release: `key.stuck` returns to 0 within a second, the log says
"it is watched again", and a fresh ten-second hold is a real one (do not let
it get there: release at three).

## Abort conditions

- Step 1 reads "the box reboots" or "nothing moves".
- `deploy.py` is refused, or the box does not come back: stop and follow the
  [update runbook](update.md), "when the box does not come back". A failed
  audit leaves the job pending: `v5update rollback` is still available, and
  it restores the g18 pair with it.
- After the drill the box does not serve the LAN on its default address:
  that is not a reset defect (the default model is the one it booted on the
  first day); read the console.

## Evidence

`_local/evidence/<date>-reset-key/`: the probe's readings, the deploy's own
directory, the rehearsal's facts and log lines, the before-and-after digests
of the table's paths, the boot log of the reset boot. The round then updates
`_local/flash-state.tsv` (the g19 row, if it was this round
that wrote it), [VERSIONS.tsv](../../VERSIONS.tsv), and the capability
inventory's row 103, which reads `partial` until this page has been walked.
