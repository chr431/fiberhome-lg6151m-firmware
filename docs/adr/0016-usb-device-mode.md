# ADR-0016: USB device mode is a point-to-point management link

Status: **accepted 2026-11-16**

> V6 applicability: V5 userspace only - historical for V6; the configfs gadget and `S18usb`/`v5usb-apply.sh` do not exist on V6, where OpenWrt owns USB configuration.

## Context

The board has one USB-C receptacle behind a SuperSpeed mux and a port
controller (`ti,hd3ss3220` at i2c 4-0x47), wired to an MT6990 MTU3 controller
that is SuperSpeed+ capable with 15 endpoints per direction. The vendor
firmware on the same silicon carries `rndis + adb + 2x acm` in one configfs
gadget and can also expose a mass-storage LUN
([capability survey](../investigations/usb-capability.md), E1-E6).

V5 shipped every gadget function and **no controller**: `CONFIG_USB_MTU3` was
unset, so `/sys/class/udc` was empty and nothing could be bound (E3). Two
measurements, five days apart, showed the same thing once a gadget *was*
bound by hand: the controller asserted `pullup D+` and the host enumerated
nothing (E7). The operator's cable is C-to-C and carries data to a phone, so
the cable and the host port are not the variable; the Type-C attach path is
(E8: the port controller has no driver, and the I2C bus it sits on registers no
adapter because the driver matches none of this board's nodes).

A USB network interface is a second way into the box. The first one (SSH on
`br-lan`) is gated by the nft ruleset; a new interface that is bridged or
forwarded by default would quietly become a LAN side door on a device that
lives in a cabinet.

## Decision

1. **Device role only.** `CONFIG_USB_MTU3=y` with `CONFIG_USB_MTU3_GADGET=y`.
   Host role (xHCI, 5 V sourcing through `drvbus-gpio`) is **not claimed**: no
   circuit evidence says this connector can power a stick.
2. **One gadget, two functions by default.** `g1` with `rndis` and `ecm`;
   `V5_USB_FUNCS=ncm` switches the network function. No ACM getty (a root
   shell on a cable), no mass storage, and no FunctionFS in a production image.
   ADB stays a separate decision under [access.md](../access.md) section 7.
3. **A link, not a bridge.** `usb0` carries a static `169.254.9.1/16` and is
   never a `br-lan` member: no bridge, no forwarding, no masquerade, no DHCP
   server. The host side gets an APIPA address of its own and can reach the
   box, and nothing else.
4. **One firewall zone.** [nft.json](../../configs/net/nft.json) gains
   `"usb"` - role `mgmt`, interface `usb0`, services `icmp` and `ssh`, no
   `forward_to`. Everything not named there stays default-drop.
5. **Absent controller, absent behaviour.**
   [S18usb](../../rootfs/etc/rc.d/S18usb) returns without creating anything when
   `/sys/class/udc` is empty, so an image whose kernel lacks the controller
   boots exactly as before. A host test holds that property.
6. **Identity.** VID/PID `0x2c7c/0x7006` - the pair the vendor image uses on
   this port, which keeps Windows' existing RNDIS path - product
   `V5 USB network`, serial derived from the LAN MAC so the host does not
   invent a new network profile every boot.

## Consequences

- The port becomes a management interface for anyone holding a USB-C cable:
  ICMP and SSH (key-only) to `169.254.9.1`. That is a deliberate, bounded
  widening of the physical attack surface, and the key-only login is the only
  gate on it.
- A laptop plugged in cannot reach the LAN or the 5G bearer through the box.
  Adding `usb0` to `br-lan` stays an operator decision, not a default; it
  needs a new ADR because it changes who is on the LAN.
- Windows binds RNDIS through the Microsoft OS descriptors the gadget
  advertises; if the lab host turns out to prefer NCM, the switch is one
  environment variable, not a rebuild.
- The kernel side rests on an inferred mapping: `mediatek,mt6990-i2c` reuses the
  mt8188 compat data ([0008](../../patches/kernel/0008-i2c-mt65xx-mt6990.patch)).
  The measurement that settles it is the port controller answering at 0x47 on
  bus 4; if it does not, the next candidate is the PMIC's own VBUS/ID path
  (`extcon_usb_microb`), which the vendor firmware also supports.
- Host role, OTG auto-switching and USB power delivery are out of scope and
  stay out of the parity matrix's claims until they are measured.

## Measured outcome (2026-11-16, alpha.23 boot)

**The link works end to end.** With kernel #28 (`boot-g14`, patches 0009 v3
and 0011) the gadget attaches from a cold boot: the host enumerates
`0x2c7c:0x7006`, Windows binds the inbox **UsbNcm** driver, `usb0` carries
`169.254.9.1/16`, ICMP crosses both ways (0.9 ms device-to-host) and
`ssh root@169.254.9.1` over the cable works. Decision 3 is now a measured
exchange, not just a configuration property.

Decisions 1, 4, 5 and 6 hold as measured at alpha.22 (UDC from boot, `usb`
firewall zone, absent-controller no-op with its host test, VID/PID identity).
Decision 2 is amended by measurement
([E13](../investigations/usb-capability.md)): the default function pair is
**`ncm ecm`** since alpha.23, because the upstream `f_rndis` presents its
control interface as Class_02/SubClass_06/Prot_00 and the lab Windows host
leaves that instance without a driver (problem code 28), while UsbNcm binds
unaided; `V5_USB_FUNCS` still selects any set. The alpha.22 paragraphs below
record the state as it was; the "no host enumeration" limitation they describe
was our own kernel's role/VBUS programming, fixed in 0009 v3 + 0011, not the
port controller - the HD3SS3220 is unpopulated on this board's wiring (its
probe fails on the vendor kernel too), the rail is on (LDO27 reads enabled
over SPMI), and **both cable types carry the attach**: A-to-C (the A host supplies VBUS
unconditionally) and C-to-C into the PC's Type-C port (the board's own CC
resistors present Rd; the absent controller is not needed for this). One
host-side note: Windows classes the unidentified USB network as Public and
drops replies to host-initiated traffic until the profile is raised - a
lab-host action, not a device fault.

## Amendment (2026-12-07): Type-C LAN bridge default with OOB fallback

Decision 3 and Consequences above originally kept `usb0` off `br-lan` on the
premise that a cabinet USB interface might become an unintended LAN side door.
Field measurement refuted that security premise: the USB-C port cannot power the
board (verified with a 100 W PD charger; the port has no PD sink/VBUS power
path), and anyone with physical access to the bottom USB-C jack already has
physical access to the RJ45 LAN jack, power plug, and reset pinhole. Treating
`usb0` as a plug-and-play LAN interface adds no new physical attack surface and
eliminates Windows APIPA identification delays while letting a direct C-to-C
connection use DHCP, Web UI, and 5G egress immediately.

Decisions 3 and 4 are amended to **Scheme A (early-boot OOB + LAN bridge by
default)**:

1. **Early boot stays OOB.** [S18usb](../../rootfs/etc/rc.d/S18usb) continues to
   bind `usb0` early in boot at static `169.254.9.1/16` with no dependency on
   `br-lan` or `dnsmasq`.
2. **Default-ON LAN bridging.** After `S35lan` establishes `br-lan`, DHCP, and
   nft, it runs [v5usb-apply.sh](../../rootfs/usr/sbin/v5usb-apply.sh), which
   reads `/data/v5/etc/usb.conf` (`lan_bridge=1` by default when absent). When
   `lan_bridge=1` and `br-lan` exists, it flushes `169.254.9.1/16` from `usb0`
   and enslaves `usb0` into `br-lan`, inheriting LAN DHCP, GUI, SSH, and 5G NAT
   (with `net.bridge.bridge-nf-call-iptables=0`).
3. **Automatic OOB fallback and Web UI toggle.** If `lan_bridge=0` (configured
   via the LAN page / `/api/v1/control/usb`) or if `br-lan` is absent, `usb0`
   remains unbridged on `169.254.9.1/16` protected by the nft `usb` zone (ICMP
   and key-only SSH only).

## Measured outcome (2026-11-16, alpha.22 boot - superseded by alpha.23 above)

