# Board and vendor-system facts inherited from V4

> Facts about this board and about the vendor firmware in slot B that V4 paid
> for with field time. They stay true for V5 because the hardware and the
> vendor image did not change. Each entry says how it was established, so a
> later reader can tell a measurement from a memory.
>
> This page does not repeat material that already has an owner elsewhere:
> partition geometry is [gpt-layout.tsv](gpt-layout.tsv), the V4 baseline hashes
> are [baseline-v4.md](../archive/reference/baseline-v4.md), the raw-shell procedure is
> [lk-raw-shell.md](../runbooks/lk-raw-shell.md), the vendor modem chain is
> [p5-modem.md](../investigations/p5-modem.md), and the bootctl writer is
> [lk-bootctrl.md](../runbooks/lk-bootctrl.md).

## 1. bootctrl at p1 offset 2060..2069

Ten bytes, as decoded during V4 drills:

| Byte | Field |
|---:|---|
| 0 | slot A priority |
| 1 | slot A TRY |
| 2..4 | reserved (read `01 00 00` in every snapshot so far) |
| 5 | slot B priority |
| 6 | slot B TRY / success |
| 7..9 | reserved (read `01 00 00` in every snapshot so far) |

Known-good values:

| State | Bytes |
|---|---|
| A active | `0f 00 01 00 00 0e 00 01 00 00` |
| B active (what the tool writes) | `00 00 01 00 00 0e 00 01 00 00` |

Read it without writing anything:

```sh
dd if=<p1 node> bs=1 skip=2060 count=10 | hexdump -C
```

The writer and its readback gate are [lk-bootctrl.md](../runbooks/lk-bootctrl.md);
never address the raw device, only `/dev/mmcblk0p1` (offset 2061 is inside the
10-byte block, offset 2061 of `/dev/mmcblk0` is GPT data).

### 1.1 Observed history

| Date | Bytes | Context |
|---|---|---|
| 2026-11-08 | `0f 00 01 00 00 0e 00 01 00 00` | V4 running from A |
| 2026-11-10 13:18 | `0f 00 01 00 00 0e 00 01 00 00` | alpha.8 booted from A |
| 2026-11-10 19:22 | `00 00 01 00 00 0f 00 01 00 00` | after two vendor B boots: A priority 0, B 15 |
| 2026-11-10 19:23 | `0f 00 01 00 00 0e 00 01 00 00` | restored to A by the lock-held run |
| 2026-11-11 16:5x | `0f 04 01 00 00 0e 00 01 00 00` | alpha.13-dev on A, just before the release flash |
| 2026-11-11 17:0x | `0e 00 01 00 00 0f 00 01 00 00` | the next boot: LK chose B and the vendor side demoted A |
| 2026-11-11 17:2x | `0f 00 01 00 00 0e 00 01 00 00` | restored from the LK raw shell |
| 2026-11-11 17:3x | `0f 01 01 00 00 0e 00 01 00 00` | one A boot later: TRY_A went 0 to 1 with no write in between |

Until 2026-11-11 every snapshot had TRY bytes of 0, and two vendor B boots
demoted A at the priority byte only. The 17:0x row is the first fallback
caused by the TRY byte.

### 1.2 The TRY_A handshake: measured, and now implemented

The open question from 2026-11-08..10 is settled. On 2026-11-11 a boot whose
p25 and p26 were the freshly flashed release pair started with TRY_A = `0x04`;
LK chose slot B and the vendor side demoted A. The image was not at fault: it
had booted from the same partitions minutes earlier. A single A boot after the
restore then took TRY_A from `0x00` to `0x01` with no bootctrl write in
between.

**Fact: this LK increments TRY_A on every slot-A boot and falls back to B when
the boot starts with TRY_A above 3.** The increment happens at boot start, so
an image that never clears the byte loses the slot after a handful of reboots
- which is exactly what happened.

The handshake is [S98v5boot](../../rootfs/etc/rc.d/S98v5boot): the last service
in `rcS` rewrites the ten bytes at p1 offset 2060 with slot A active and
TRY_A = 0, then reads them back. It runs only when the four-fold p26 gate holds
(the same conditions [p26_gate.py](../../tools/devkit/p26_gate.py) verifies on
the host) and only from a slot-A boot. A rootfs that cannot reach the end of
`rcS` never clears the byte, so LK still retries it. Decision and
alternatives: [ADR-0014](../adr/0014-boot-success-handshake.md).

Operational consequence: after any unexplained fallback to B, read the
bootctrl bytes before diagnosing the image. `0f 04 ...` at boot start is a
TRY overflow, not a bad kernel or rootfs.

## 2. What a vendor B boot does to slot A

Two different behaviours were observed, and they are not the same event:

| Event | Effect on A |
|---|---|
| plain vendor B boot (2026-11-09 twice, 2026-11-10 twice) | A priority set to 0; p25/p26 left intact (2026-11-10 verified by hash: alpha.8 boot image and alpha.8 rootfs unchanged) |
| LK fallback to B after a failed A boot (2026-11-09) | vendor side restores **both** A partitions: p25 becomes the stock boot image, p26 the vendor rootfs byte-identical to p39 (the writer and its exact trigger, identified 2026-11-22: [ab-slot-vendor-overwrite](../investigations/ab-slot-vendor-overwrite.md)) |
| LK fallback to B, then A restored from the LK raw shell (2026-11-13) | p25 was the **stock boot image** again; only p26 held our image, because that is the partition the shell had written |

So "the vendor slot clobbers A" is true for a fallback, not for every B boot.
Check p25/p26 hashes before acting on either assumption; the 2026-11-10 check
was: p25 `5283bb92…` (alpha.8 boot), p26 prefix `bb3fcbf0…` (alpha.8 rootfs).

**Operational rule (cost five power cycles on 2026-11-13).** A return to slot A
after a fallback must restore **p25 as well as p26**. Restoring only p26 leaves
LK booting the stock vendor kernel - the cmdline says so itself
(`init=/etc/preinit` with our `root=`) - and that kernel has no devtmpfs
(section 3), so /dev stays empty, /data never mounts and the box comes up
looking like a broken image: busybox init cannot open `ttyS0` from our inittab
and `v5super` respawns on a `bind()` that cannot succeed. Verify with
`uname -r` **in a trapped raw shell** before believing an image is at fault:
the vendor kernel answers 5.15.x, ours 6.18.44-v5.

## 3. The vendor rootfs as a work environment (B slot, and raw shells)

Measured on 2026-11-10 in the vendor rootfs under `init=/bin/sh`:

- the rootfs is read-only; `/dev` is the rootfs directory and holds only
  `console`, so block nodes must be made under a tmpfs
  (`mount -t tmpfs tmpfs /mnt`, then `mknod` with the major:minor from
  `/proc/partitions`);
- `mount -t devtmpfs devtmpfs /dev` fails with "No such device" on the vendor
  5.15.134 kernel: plan for no devtmpfs;
- `/dev` itself takes a tmpfs (measured 2026-12-04): `mount -t tmpfs tmpfs /dev`,
  then `mknod /dev/null c 1 3`, `/dev/console c 5 1`, `/dev/ttyS0 c 4 64` succeed
  and a background job runs. On the rootfs directory itself `mknod /dev/null`
  fails with `Read-only file system`, and busybox kills every background job
  with `can't open /dev/null`. A normal boot never sees this: the vendor init
  mounts its own `/dev`;
- `/proc` is not mounted: `cat /proc/cmdline` fails until `mount -t proc proc /proc`;
- `sha256sum`, `md5sum` and `hexdump` were present at `/usr/bin`; `od` was not.

Note the conflict with [lk-raw-shell.md](../runbooks/lk-raw-shell.md) section
10, which records a raw shell with `md5sum` but no `sha256sum`/`hexdump`.
Both are field observations from different sessions; which tools exist may
depend on the image that was booted. Probe with `which` instead of trusting
either list.

### 3.1 Networking from the vendor side

- `wget` is `uclient-fetch` and is broken: it reports "Operation not
  permitted" without sending a SYN. Use `/fhrom/bin/curl` with
  `export LD_LIBRARY_PATH=/fhrom/lib:/fhrom/usr/lib` (V4 finding, still the
  only working transfer primitive in that rootfs).
- Under `init=/bin/sh` the vendor DSA init never runs, so `eth1` exists but
  has no carrier: large payloads need a booted system.

## 4. LED and GPIO map

The case-facing inventory - the five lamps in their order, the three bottom
connectors and the five back-panel items, with the function each one has - is
[board-io-registry](board-io-registry.md). This section owns the electrical map
beneath it: which channel, on which pad, and how that was established.

From the V4 board probing (FINDINGS claim `CLM-LED-WRITE`, reproduced in
`V4/docs/ARCHITECTURE.md`). **Bound since 2026-11-17** (kernel boot-g15:
`CONFIG_LEDS_GPIO=y` + the `pwm-leds` compatible fix): the old global
numbers map to gpiochip offsets 191/194-199, and the board DT's `gpio_leds`
node drives the seven `lg6851f:` panel channels (and the WAN lamp's
`5g_evb_voice`) through `/sys/class/leds` - the bring-up and the residuals
are in [hw-surface-bringup](../investigations/hw-surface-bringup.md):

| Indicator | Control (V4 sysfs GPIO -> DT channel) |
|---|---|
| WiFi | GPIO 467 -> `lg6851f:wifi` (pio 191) |
| 5G signal columns | GPIO 470-475 -> `lg6851f:{4g,5g}-{good,fair,bad}` (pio 194-199, tri-colour pairs per technology) |
| WAN (the front panel's top lamp, `LED-WAN`) | gpio-leds `5g_evb_voice` (GPIO 292), driven by `v5led` from `network.path` + `network.wire_probe`: lit only when the wire is the winning egress and its first hop answers; dark on a cellular-only path or a down/unknown probe. The DT node's "voice" name is historical. |
| PMIC RGB | four MT6361 isink LEDs exist (`5g_evb_{air_plane,net_status,system}`) but are not wired to the case; do not drive them |
| LCD backlight | `pwmleds` node: the compatible is fixed and the probe runs, but the PWM provider never appears (-EPROBE_DEFER, 2026-11-17); no LCD is fitted |

The 4G and 5G labels are **not in colour order**. Physical 4G is 470
green / 471 orange / 472 red, which matches `4g-good/fair/bad`; physical
5G is 475 green / 473 orange / 474 red, while the DT labels are
`5g-good` / `5g-bad` / `5g-fair`. `v5led` maps the logical amber to the
orange channel and logical red to the red channel; the label names are
historical. The 2026-11-22 report ("5G sometimes red") was a healthy *fair*
reading lighting the red channel because the table trusted the label order.

Red is the data plane's verdict, not the radio's: `modem.sim=absent|locked`
or `modem.data_if_up=0`. A card pull leaves the old `wwan0` address behind,
so `data_if_up` can still read 1; the card's `AT+CPIN?` answer is what reds
the panel at once (2026-11-23).

Two V4 lessons come with the map, because they cost real time - both are
now v5led's rules (absolute rewrite every 2 s with read-back; dark beats a
guessed column):

- edge-triggered writes lie: V4's first LED manager only wrote when the state
  string changed and went five hours without one write; the fix was to rewrite
  the absolute level every 2 s and read the GPIO back;
- an indicator must reflect the data plane, not the interface: lit because a
  netdev exists is a false report.

### 4.1 The case keys (read 2026-11-27)

| key | pio offset | where it is named | who reads it |
|---|---|---|---|
| Reset (the hole on the bottom label) | 110 | the vendor's board driver table: `IN_SYS_RESET`, its GPIO 386, for hardware word `0x10007060`; **no node in the stock DTB**; `button-reset` in the board DT since g19 | the vendor's `peripheral`, every 100 ms; V5's `v5keyd` ([ADR-0043](../adr/0043-reset-key.md)) |
| WPS / MESH | 1 | both sources: the stock DTB's `WPS_KEY` and the vendor table's `IN_WPS_SET` (its GPIO 277); `button1` in the board DT | nobody in V5 |
| EVB `RESTORE_KEY` | 6 | the stock DTB only - MediaTek's EVB node; `button0` in the board DT, reporting `KEY_RESTART` like the Reset key until a press has shown which pad a unit's hole is on | nobody in the shipped firmware; `v5keyd` reads it as the Reset key |

The vendor's global numbers map onto pio offsets as offset + 276, and two
pins in the same vendor table check that against hardware that works: the
WiFi lamp is 467 there and pio 191 in the table above, and the WPS key is 277
there and pio 1 in the DT. The stock DTB describes MediaTek's EVB - it
carries none of the seven panel lamps either - and the product's differences
live in the vendor's own driver table. So the WPS key agrees between the two
sources and the Reset key does not.

On the box under V5 (2026-11-26): pio 6 and pio 1 read released and stayed
quiet for 60 s; pio 110, exported by hand under the device lock, read a solid
high for 30 s - a pulled-up input nobody is pressing. Every source makes both
keys active-low. The vendor's PMIC keys (`PWRKEY`, `RESETB`) are a third path,
the vendor's input device 0, and no V5 kernel binds them.

**The case's POWER key is the MT6361's `PWRKEY` (2026-11-27).** A read-only
SPMI peek saw bit 4 of the MT6361's `0x0c0` change with the operator's press
(0 pressed, 1 released); the register numbers were recovered from the
vendor kernel's `mt6361-keys` driver, which has no symbols. V5's `poweroff`
removes power, a press of about 3 s brings an off box back, and the PMIC
cuts power by itself 8.2-8.5 s into a press on a running box. The mode
registers `0x202`-`0x205` do not hold what the device tree asks for, and
the meaning of the mode numbers is unknown: nothing in V5 writes them
([ADR-0044](../adr/0044-power-key.md); evidence
(local workstation capture)). The WPS key on pio 1 was pressed
and read the same day with a trial reader; it has no function
((local workstation capture)).

**Not yet read: a press.** That this unit's hole is on pio 110 is one probe
away ([runbook](../runbooks/reset-key.md)). Evidence:
(local workstation capture) and
(local workstation capture).

## 5. The RTC exists, and it restarts at power-on

The board's clock is an RTC cell of the MT6685 companion chip on the
application SPMI bus (USID 9, register block at `0x580`); the stock DTB
declares it and the vendor kernel bound it as `rtc0`
([rtc-hardware](../investigations/rtc-hardware.md)). It does **not** keep
time across a power cut: measured 2026-11-24 on the running kernel, the
counter equals power-on uptime plus a constant 3 s, and its calendar reads
the reset state (day 1, month 1, hour 0). So until NTP succeeds, `date` is
wrong and every timestamp derived from it is wrong (V4 once mis-read a
7-minute offset as an uncommanded reboot). **Since 2026-11-17 the time
service owns this** ([time-service.md](time-service.md)): v5timed steps the
clock on a validated SNTP answer once the bearer is up, and the health
plane's `time.sync` row says whether it has. Before the first sync of a boot,
correlate host and device events with an explicit anchor (uptime or a marker
line), never by subtracting absolute epochs.

## 6. The two wired ports

Measured on 2026-11-13, by PHY identity on the MDIO bus and by which jack the
link comes up on:

| Jack | Speed | netdev | MDIO PHY id | PHY driver |
|---|---|---|---|---|
| bottom | 1G | `eth0` | `0x001cc916` | RTL8211F |
| top | 2.5G | `eth1` | `0x001cc849` | RTL8221B |

The DT binds `mac@0` to the 1G PHY and `mac@1` to the 2.5G one, and the
driver names netdevs in DT order, so the table above follows the DT - not the
V4 convention, which called the top port `eth0`. The DT is deliberately not
swapped: that would mean a p25 change and a full-pair flash for no functional
gain, so the netdev names stay and the roles are assigned on top of them.

**The roles are therefore the reverse of the jack order**: `eth0` (bottom,
1G) is the LAN port and `eth1` (top, 2.5G) is the uplink port
([split record](../investigations/wired-lan-wan-split.md)). Measured on the
2.5G segment in one window: RSTP BPDUs (bridge id `80:00` plus the operator
switch's own address), an operator PDU with ethertype `0x8918`, and no DHCP
offer, EAPOL frame or VLAN
tag. That segment is an access port on someone else's switch, which is why the
uplink is not a bridge member.

## 7. Small but expensive facts

| Fact | Consequence |
|---|---|
| `/tmp` is tmpfs | anything that must survive a reboot goes to `/data`; a file "disappearing" after a restart is expected |
| vendor load average sits near 7 with the CPUs mostly idle | a load-based health judgement is wrong on the vendor side; check `procs_blocked` and CPU idle together |
| the console line editor truncates long lines | keep device commands short; a long `base64` burst must be bounded with `head -c N` |
| CH340 port can wedge after a cable replug | if the port opens but never answers, replug the adapter; do not kill the holder (it wedges the driver), release it through the serial server's QUIT instead |

## 8. Provenance

The facts above were read out of the V4 workspace on 2026-11-10; see
[v4-migration.md](../archive/reference/v4-migration.md) for the file-level mapping and for what was
deliberately left behind.
