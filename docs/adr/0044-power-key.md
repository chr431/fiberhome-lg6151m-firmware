# ADR-0044: the POWER key shuts the box down cleanly, held for four seconds

> Status: **accepted 2026-11-27** by the Lead in the working session: the four-second
> threshold, and no LED effect for a first version.

> V6 applicability: holds for V6 unchanged - ADR-0060 decision 2 carries `v5keyd` and the PMIC key module over as platform assets.

## Context

The case has a `POWER` key on its back panel, and V5 gave it no function: no
kernel input device carried a power key and nothing read one. The only
recorded path was the PMIC's own `PWRKEY`, which the vendor image exposed as
its input device 0 - and no measurement on this unit tied the button to that
pad.

Five readings on the box (2026-11-27,
(local workstation capture)) settled the hardware:

1. **The key is the MT6361's `PWRKEY` pin.** A read-only SPMI peek saw the
   level register `0x0c0` change with the operator's press. The register
   numbers were recovered from the vendor kernel's `mt6361-keys` driver, which
   carries no symbols: bit 4 of `0x0c0` is the level, 0 pressed and 1
   released. Linux 6.18 has no driver for this PMIC's keys.
2. **`poweroff` removes power.** V5's own command took every lamp out,
   the power lamp included. No PMIC register had to be found or written.
3. **A press of about 3 s brings an off box back.** A short press does not:
   the PMIC has a power-on hold time.
4. **Held on a running box, the PMIC cuts power by itself 8.2-8.5 s after
   the press began** - a hard cut, with nothing in V5 running.
5. The PMIC's mode registers (`0x202`-`0x205`) do not hold what the device
   tree asks for (the vendor driver rewrote them; V5's kernel has no driver),
   and the meaning of the mode numbers was not found. **Nothing in V5 writes
   them.**

So the key already works as a power switch without any code: hold it long
enough and the box goes off - as a hard cut - and a hold brings it back.

## Decision

**`v5keyd` reads the POWER key, and a hold of 4 s is a clean shut-down.**

- A read-only kernel module, `mt6361-pwrkey`, polls bit 4 of `0x0c0` every
  20 ms and reports `KEY_POWER`. It requests no interrupt and writes no
  register: the PMIC's mode and time registers stay exactly as the preloader
  left them.
- `v5keyd` applies the Reset key's own gesture rule (ADR-0043) to it. Held
  for `--power-hold-ms` (4000) it runs `/bin/poweroff` - BusyBox init's
  orderly stop, a TERM to every process, then the PMIC removes power. A
  shorter press does nothing, and says so in the log. A key that is down
  when the daemon starts is ignored until it is seen up.
- The threshold is **well under the PMIC's own cut at 8.2 s**, because the
  clean shut-down has to be *finished* before it: the command line refuses
  `--power-hold-ms` at or above 8000. A user who simply keeps holding gets
  the PMIC's hard cut at about 8 s; V5 cannot prevent that and does not try.
- The key is **optional**. A kernel without the module has no `KEY_POWER`
  device; the daemon keeps the Reset key as before. The module needs the
  SPMI controller (`spmi`, `spmi-devres`, `spmi-mtk-pmif`), which this
  kernel builds as modules
  ([ADR-0012](0012-source-built-implementation-boundary.md)); the
  Consequences say how an image loads them.
- No LED effect: the first version changes no panel picture.

Fact: `power.state` - `idle`, `hold:<n>`, `off`, `stuck`.

## Consequences

- **The key is a power switch with a safe path and a floor.** Normal use
  always ends in the orderly stop; the hard cut at 8 s is what a jammed key
  or a stubborn hand gets, and it is the PMIC's, not a V5 failure.
- **The clean shut-down has about 4 s to finish.** Measured on the box, the
  box stopped answering within 0.2 s of the command (from `/data` on
  2026-11-27), and in the image (2026-11-28) the stream watching it, a line
  every 0.24 s, lost the box one line after the threshold; both times it
  was off until the operator's press. How long init's stop takes before the
  PMIC removes power was not measured. A future service that stops slowly
  must not push that past the cut.
- **The PMIC stays untouched.** Nothing in V5 writes an SPMI register: the
  power-on hold time, the long-press cut and the modes are the preloader's.
  A later change to them (a longer cut, a shorter wake) is a separate
  decision with its own register evidence.
- **An image carries the four modules and loads them at boot.**
  `tools/build/pmic_overlay.py` (the `pmic-modules` stage of
  `image_build.py`) takes the three controller modules from the kernel's
  own build directory, builds the key's driver against the same tree,
  proves the kernel release and the symbol closure, and stages them as a
  rootfs overlay root; `S06v5pmic` loads them. `v5keyd` waits for the
  device (`--power-wait-ms`), because the supervisor starts it before any
  boot script runs.
- **The driver taints the kernel `O`** - 4096 in
  `/proc/sys/kernel/tainted`, `Tainted: G O` on a stack trace - because it
  is built out of the tree and carries no `intree=Y`. Measured on
  `5.0.0-alpha.43.dev.5` (2026-12-03): it is the only loaded module with a
  taint; the five WiFi modules and the three SPMI controllers are in-tree
  builds. A taint of `O` on this image means this module and nothing else
  ([p4-wifi.md](../investigations/p4-wifi.md), E15).
- Holding the key for 3 s while the box is off powers it on; V5 has no part
  in that and nothing to document beyond the fact.

## Alternatives considered

- **A separate `v5powerd`.** Rejected: this daemon is the one place that
  decides what a press means, and a second daemon is a second opinion and a
  second supervised service for one more input device.
- **An interrupt-driven driver**, as the vendor's is. Rejected for a first
  version: it would request one of the PMIC's interrupts through the SPMI
  irq domain and clear its status bits, which is a write by another name.
  At 20 ms a poll resolves the hold to well under the tolerance the threshold
  needs.
- **Writing the PMIC's mode registers** to move its hard cut or lengthen the
  power-on time. Rejected: the mode numbers' meaning is unknown, and the
  first SPMI write on this board should not be a guess about power.
- **A larger threshold (5 s, as first proposed).** Rejected once the cut was
  measured at 8.2 s rather than "about 10": it left too little for the stop.

## Verification

- Host: `tests/unit/p2_scenarios.py` `power_key` - a short press, a hold
  through the threshold with the real binary and a venue tool, the
  `--no-poweroff` switch, the two keys not firing each other, a key down at
  the start, `--no-power`, and the refused ceiling.
- Box, from `/data` (no image): the driver registered `mt6361-pwrkey` on
  `/dev/input/event1` with `KEY_POWER`; a trial `v5keyd` logged `power key
  held 4006 ms: the box is shut down` and `poweroff asked`, and the box
  stayed off until the operator's press brought it back on the image.
- Box, in the image (`5.0.0-alpha.40.dev.1`, put on by the update chain on
  2026-11-28, (local workstation capture)): the four
  modules load 4 s into the boot and the boot log says `pmic: the POWER key
  is read by v5keyd`; one `v5keyd` watches `/dev/input/event1` at
  `hold=4000 ms` and `power.state` reads `idle`. The operator's 650 ms
  press logged `under the 4000 ms threshold: nothing done`; a hold logged
  `power key held 4007 ms: the box is shut down` and `poweroff asked`, and
  the SSH session it was watched through closed 4.0 s after the press
  began. The operator's next press brought the box back on the same image
  with the LAN port up.
- Not yet: how long init's stop takes before the PMIC removes power (the
  serial console carried nothing across either shut-down), and a long soak
  of the key.
