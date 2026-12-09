# USB capability survey: what this port can carry, and what each function needs

## Question

The operator wants the USB port finished, and remembers RNDIS and ADB as
the functions it should carry. Which USB functions can **this hardware**
actually realize - the MT6990 controller, the board wiring, and the gadget
stack - and for each one: what does the V5 image already contain, what is
missing, and is it missing in the kernel, in user space, or on the cable?

This is a **survey**, not an enablement. Nothing here turns ADB or a USB
network on; [access.md](../access.md) section 7 still owns that decision.

## Method

1. **Controller and board, from the device tree.** The V5 DTB in
   `/sys/firmware/devicetree/base` on the running device, and the vendor DTS
   recovered earlier into `_local/work/vendor/vendor.dts` (its
   `/chosen/__symbols__` names the same nodes, so the two can be compared
   node by node).
2. **The running kernel, measured.** `/proc/config.gz` from the device
   (6.18.44-v5 #22, alpha.21) saved verbatim to the evidence folder.
3. **The vendor kernel, measured.** The vendor boot image
   (`_local/work/vendor/p38-boot.img`, kernel 5.15.134) carries an embedded
   config; the gzip blob was inflated from the `Image` and is now
   `_local/work/vendor/vendor_config_extracted.txt` (6055 lines).
4. **The vendor user space, read-only.** p39 was mounted
   `-t squashfs -o ro` on the device, the USB pieces copied out, and the
   mount dropped again. p39 was not written.
5. **A measurement on the port.** With the device lock held, `mtu3.ko`
   (the 2026-11-09 RAM-only build, sha256 `005ebc8c...`) was loaded, a
   configfs gadget bound, and the PC side enumerated before and during.
   Reverted in the same session (`gadget-down.sh`, `rmmod mtu3`).
6. **The host side.** `Get-PnpDevice` over `USB*` before and during the
   bind, plus the System event log for the window.

Evidence and raw captures: (local workstation capture).
The earlier RNDIS history is [usb-net.md](usb-net.md); this page owns the
capability matrix and links back to it.

## Evidence

### E1. The controller is one SS+ capable device/host port with 15 endpoints each way

The booted DTB describes one USB controller:

    usb@11201000 { compatible = "mediatek,mtu3";
                   reg-names = "mac", "ippc", "spm", "pericfg";
                   phys = <usb2-phy0 3>, <usb3-phy0 4>;
                   dr_mode = "otg"; maximum-speed = "super-speed-plus";
                   mediatek,force-vbus; mediatek,usb3-drd; usb-role-switch;
                   xhci0@11200000 { compatible = "mediatek,mtk-xhci"; }; }

Loading the driver (E7) printed what the IP actually is:

    mtu3 11201000.usb: IP version 0x1007(U3 IP)
    mtu3 11201000.usb: max_speed: super-speed-plus
    mtu3 11201000.usb: fifosz/epnum: Tx=0x4c00/15, Rx=0x4c00/15
    mtu3 11201000.usb: dma mask: 36 bits
    mtk-xsphy 11ec3000.usb-phy0: u3_phy_instance_power_on(1)

So the port is a USB 3.x SuperSpeed+ dual-role controller with a USB 2 and a
USB 3 PHY, and the driver reports an endpoint count of **15 in each direction**
(`Tx=0x4c00/15, Rx=0x4c00/15`; whether that count already includes the control
endpoint is a driver detail, not a limit here) - more than any composite this
project would build, since the vendor's four-function default uses about
eleven. Endpoint budget is not a constraint on anything below.

### E2. The connector is a Type-C receptacle behind an HD3SS3220, with a PMIC VBUS/ID path

The device tree carries both attach paths at once:

- `i2c@11d42000/hd3ss3200@47 { compatible = "ti,hd3ss3220"; reg = <0x47>;
  interrupts = <8 2>; }` - a Type-C DRP port controller with the SuperSpeed
  mux, interrupt on PMIC GPIO 8. This is the part that presents Rd/Rp,
  reports orientation and steers the SS pair.
- `extcon_usb { compatible = "mediatek,extcon-usb"; drvbus-gpio = <PMIC 46>; }`
  - the role-switch endpoint the mtu3 node points at, and the "drive VBUS"
  line for host mode.
- `spmi@12804000/mt6361@4/extcon_usb_microb { id-gpio = <PMIC 45>;
  drvbus-gpio = <PMIC 46>; interrupts = "vdet"; }` - a micro-B style ID and
  VBUS detector on the PMIC, kept in the same DT.
- `LDO27 { regulator-name = "vusb"; }` is the `vusb33-supply` of the
  controller.

The vendor's own init script confirms which path is live: it looks for
`/sys/devices/platform/11d42000.i2c/i2c-4/4-0047/typec_reg` and, when that
node is absent, falls back to forcing device mode through a vendor sysfs
attribute. So boards of this family exist in both wirings, and the DT keeps
both.

### E3. V5's kernel has every gadget function and no controller

From the running kernel's config (`/proc/config.gz`, 6.18.44-v5 #22):

    CONFIG_USB_GADGET=y  CONFIG_USB_CONFIGFS=y  CONFIG_CONFIGFS_FS=y
    CONFIG_USB_F_ACM=y CONFIG_USB_F_SERIAL=y CONFIG_USB_F_NCM=y
    CONFIG_USB_F_ECM=y CONFIG_USB_F_RNDIS=y CONFIG_USB_F_MASS_STORAGE=y
    CONFIG_USB_F_FS=y
    CONFIG_USB_CONFIGFS_{SERIAL,ACM,NCM,ECM,RNDIS,MASS_STORAGE,F_FS}=y
    # CONFIG_USB_CONFIGFS_{OBEX,ECM_SUBSET,EEM,F_LB_SS,F_HID,F_PRINTER} is not set
    # CONFIG_USB_MTU3 is not set          <-- no UDC
    # CONFIG_USB_XHCI_HCD is not set      <-- no host role
    # CONFIG_TYPEC is not set
    # CONFIG_EXTCON is not set
    # CONFIG_USB_ROLE_SWITCH is not set
    CONFIG_I2C_MT65XX=y                   <-- but see E8: no adapter registers
    CONFIG_PHY_MTK_XSPHY=y

Read the other way round: RNDIS, ECM, NCM, ACM, generic serial, mass storage
and **FunctionFS** are all in this image today. The function classes that are
one Kconfig line away are OBEX, EEM, HID and printer; the ones that are not
available in this build at all are UAC1/UAC2/MIDI (no `CONFIG_SND`), UVC (no
`CONFIG_MEDIA_SUPPORT`) and MTP (Android-only, not upstream).

### E4. The vendor kernel does the whole stack on the same silicon

Inflated from the vendor `Image` (5.15.134):

    CONFIG_USB_MTU3=y  CONFIG_USB_MTU3_DUAL_ROLE=y
    CONFIG_USB_XHCI_HCD=y  CONFIG_USB_XHCI_MTK=y
    CONFIG_TYPEC=y  CONFIG_MTK_USB_TYPEC=y  CONFIG_TYPEC_HD3SS322=y
    CONFIG_EXTCON_MTK_USB=y  CONFIG_USB_ROLE_SWITCH=y
    CONFIG_USB_F_FS=y CONFIG_USB_F_MASS_STORAGE=y CONFIG_USB_F_ACM=y
    # CONFIG_USB_CONFIGFS_RNDIS is not set
    # CONFIG_USB_CONFIGFS_ECM is not set
    # CONFIG_USB_CONFIGFS_NCM is not set

That last triple is the interesting part: the vendor product does RNDIS (E5)
while upstream RNDIS is **off**. The reason is E6.

### E5. The vendor user space proves RNDIS, ADB, ACM and UMS on this port

`/etc/init.d/usb.init` (p39) builds one configfs gadget and picks a function
set from the boot mode:

| config | functions | VID/PID |
|---|---|---|
| `rndis_adb_dualacm` (default, `mipcboot=0`) | `rndis.gs4` + `ffs.adb` + `acm.gs0` + `acm.gs1` | 0x2c7c / 0x7006 |
| `adb_3acm` (`mipcboot=1`) | `ffs.adb` + three ACM | 0x2c7c / 0x202F |
| `dualacm` (boot mode 1) | `mass_storage.usb0` + two ACM | 0x2c7c / 0x7005 |

It also sets the Microsoft OS descriptors (`os_desc/qw_sign = MSFT100`) that
Windows needs for RNDIS, mounts FunctionFS on `/dev/usb-ffs/adb` (uid/gid
2000) and starts `/sbin/adbd_usb` (134,312 B, ELF64 aarch64) against it.
`mtk_usb_tether_on.sh` then adds `rndis0` and `ecm0` to `br-lan`, and
`mtk_usbnet_switch.sh rndis|ecm|ncm` re-links `b.1` to the chosen function.
`switch_otg_daemon` reads `/sys/devices/platform/11201000.usb/iddig_state`
and writes the vendor's `mode` attribute to swap host/device. `usbmount`,
its udev rules and the block hotplug handler are the host-role half.

So on this exact board, with the vendor's kernel and user space, USB carries
a **tethering network, ADB, two or three AT serial ports and a mass-storage
LUN**, and can act as a host for a stick. RNDIS and ADB are not aspirations;
the vendor ships both.

### E6. Vendor RNDIS is a MediaTek function module, not upstream's

p39 carries `/lib/modules/5.15.134/usb_net.ko` (122,000 B) plus
`/etc/modules.d/99-usb_net` (`usb_net uether_rx_profile=0
uether_tx_profile=0`). Its strings name `rndis_alloc`/`rndis_bind`,
`ecm_alloc_inst`/`ecm_bind`, a full NCM implementation
(`ncm_wrap_ntb_mtk`, `mtk_ndp`/`mtk_ntb`), `usb_function_register`,
`alias=usbfunc:ecm`, HWNAT hooks (`uether_rx_hwnat_enable`,
`MTK_USB_NET_HWNAT_SUPPORT`, PPE/USB suspend) and a build path out of
`thd_sdk_mtk_t830_be5000`. It registers the `rndis`/`ecm`/`ncm` configfs
function names itself, which is why the vendor config can leave the upstream
ones off.

**Consequence for V5:** the vendor's hardware-NAT fast path is not something
this project would take; upstream `f_rndis`/`f_ecm`/`f_ncm` are already in
the V5 image and are the supported equivalents. Expect lower throughput than
the vendor's PPE-offloaded path until that is measured on the wire.

### E7. Measured 2026-11-16: the gadget binds, the host never appears

With the device lock held and the operator's cable in place:

| step | measured |
|---|---|
| `insmod mtu3.ko` | RC 0; `11201000.usb` appears in `/sys/class/udc`; state `not attached`, `maximum_speed=super-speed-plus` |
| gadget (`RNDIS + ACM`) | bound to `11201000.usb`; dmesg `gadget (super-speed-plus) pullup D+`; `usb0` created with 169.254.9.1/16, `NO-CARRIER` |
| gadget (`RNDIS` only, second run) | same: bound, `pullup D+`, state still `not attached`, `current_speed=UNKNOWN` |
| PC enumeration during the bind | 25 `USB*` PnP entries before, 25 during, `diff` empty - no new device, no unknown device, no problem device; no MediaTek `VID_0E8D` device; the System log for the window has no USB event |
| revert | `gadget-down.sh` + `rmmod`: UDC count 0, `usb0` gone, links and addresses unchanged, `pullup D-` |

This reproduces the 2026-11-09 result exactly (E9 of [usb-net.md](usb-net.md)):
every software layer below the connector works, and the host on the other
side of the cable sees nothing at all. `mediatek,force-vbus` makes the driver
ignore VBUS, so the SoC-side `not attached` means only "no host reset
arrived"; it does not tell us whether 5 V is on the connector.

### E8. The Type-C attach path has no driver, and the SoC's I2C controllers do not register

Measured on the running kernel:

    /sys/bus/platform/devices: 11d40000.i2c 11d41000.i2c 11d42000.i2c 11d43000.i2c ...
    /sys/bus/platform/drivers/i2c-mt65xx: bind uevent unbind          (nothing bound)
    /sys/bus/platform/devices/11d42000.i2c/driver: absent
    /sys/class/i2c-adapter: No such file or directory

So the HD3SS3220 at `4-0047` cannot be reached even if a driver existed, and
`CONFIG_TYPEC`, `CONFIG_TYPEC_HD3SS3220`, `CONFIG_EXTCON` and
`CONFIG_USB_ROLE_SWITCH` are all off anyway. Today the port can only be used
in the forced peripheral role of E7.

**Root cause, found in the source on 2026-11-16: the driver matches none of
this board's I2C nodes.** The driver is built in and its platform driver is
registered - the empty `/sys/bus/platform/drivers/i2c-mt65xx` directory is that
driver asking for work - but our device tree gives every controller
`compatible = "mediatek,mt6990-i2c"` (board DTS, the `i2c@11d42000` node; the
next one adds a `mediatek,mt6873-i2c` fallback), and
`drivers/i2c/busses/i2c-mt65xx.c` carries twelve `of_device_id` entries -
mt2712, mt6577, mt6589, mt7622, mt7981, mt7986, mt8168, mt8173, mt8183, mt8186,
mt8188, mt8192 - **none of which is mt6990 or mt6873**. `of_match` therefore
fails, `probe` is never called, and no adapter appears; it is not a clock, a
regulator or a pinmux question. The fix is one table entry (or a DT fallback
string) plus the matching compat data, which is source work on the p25 lane.

### E9. ADB: the kernel side is here, the daemon is not, and the decision is not made

- `CONFIG_USB_F_FS=y` + `CONFIG_USB_CONFIGFS_F_FS=y`: FunctionFS is in the
  image, which is the only kernel feature adbd needs.
- No `adbd` anywhere in the V5 image (`/usr/bin/adbd`, `/usr/sbin/adbd` both
  absent); the vendor has `/sbin/adbd_usb` and it runs on this silicon (E5).
- [access.md](../access.md) section 7 requires an ADR, a dev-only build flag
  or runtime switch, authorised keys and a production assertion that keeps
  `adbd` and keys out of the prod image. [roadmap.md](../roadmap.md) prices it
  at 8-10 person-days (A1 build evaluation, A2 spike, A3 gadget integration,
  A4 tests).
- The daemon itself is the real cost: AOSP's `adbd` is reported to build for a
  Linux host as well as for Android (Cuttlefish uses that path), but a
  musl/aarch64 build has not been attempted here, and a smaller third-party
  implementation would need its own review.

### E10. Host role is described but not built

The DT has the xHCI child, the vendor enables `CONFIG_USB_XHCI_MTK=y`, and
the vendor user space mounts USB sticks (`usbmount`, udev rules, block
hotplug). VBUS for host mode would come from `drvbus-gpio` (PMIC GPIO 46) -
there is no 5 V boost described in the DT, so whether the connector can
*source* VBUS to a stick is an electrical question this survey cannot answer.
V5 has no xHCI and no VBUS control, so host role is out of scope until
someone wants a stick or a dongle on this port.

### E11. The p25 boot that measured it (2026-11-16, kernel `#23`)

`boot-g8.img` (sha256 `543623ab…`) carries patches 0002-0008 and the USB
fragment, and was written to p25 behind the plan's sha256 gate. On its own boot:

- `mtu3 11201000.usb` probes at 1.5 s from the built-in driver - `IP version
  0x1007(U3 IP)`, `max_speed: super-speed-plus`, `fifosz/epnum: Tx=0x4c00/15,
  Rx=0x4c00/15`, `dma mask: 36 bits`, `dr_mode: 3, drd: auto` - and
  `/sys/class/udc/11201000.usb` exists with no module load. That closes the gap
  E1/E7 named: the controller is no longer missing.
- A configfs gadget binds: `gadget (super-speed-plus) pullup D+`, `usb0` up at
  `169.254.9.1/16`. The controller's `state` stays `not attached` and the PC's
  `USB\*` device list does not change.
- `/sys/bus/i2c/devices/4-0047` exists, `name = hd3ss3220`, `modalias =
  of:Nhd3ss3200T(null)Cti,hd3ss3220` - and has **no** `driver` link. The driver's
  `probe` needs a `connector` child node (or a graph endpoint) before it reads a
  register; with neither it returns `-ENODEV` silently.
- The bus itself is not healthy: `i2cget -y 1 0x55 0x00` refuses an absent
  address in the normal way (`No such device or address`), while the same call on
  bus 4 - and on bus 3 - times out at every address, present or absent. A timeout
  at an absent address is the controller, the pads or the supply, not the slave.
  Our DTS node carries no `pinctrl-0`, so the pads' state is whatever the
  bootloader left.
- **Probing bus 4 by hand wedged the board once**: after a scan and a debugfs
  mount the console dropped and the board rebooted (00:44), coming back on slot A
  with kernel `#23`. Not repeated; the next round starts at the supply and the
  pin state instead.

(local workstation capture) holds the boot's
own lines.

### E12. The DT describes the port now, and the driver binds far enough to time out (2026-11-16)

Three things were wrong, and only one of them was the DT.

**1. The connector child was missing, and that was the `-ENODEV`.** With a
`connector` node under `hd3ss3200@47` (patch 0010) the probe reaches the part:
`hd3ss3220 4-0047: probe with driver hd3ss3220 failed with error -110` and
`probe of 4-0047 returned 110 after 2081001 usecs` - an I2C timeout of 2.08 s,
which is the controller's own, not a NACK. The parent controller's probe
envelope carries the same 2.08 s (`probe of 11d42000.i2c returned 0 after
2082417 usecs`, where every other controller returns in under a millisecond).

**2. The timeout is not the part's.** An absent address on a healthy bus gets a
NACK (bus 1: `No such device or address`), and so does a bus whose pull-ups
hold the lines high with every slave unpowered. Bus 4 times out at *every*
address, present or absent, which is what a controller that never completes a
transfer looks like. The first suspect is patch 0008: its register mapping for
`mediatek,mt6990-i2c` is **inferred** from the DT's controller page plus a
0x80 DMA window, and it reuses the mt8188 data. That is a hypothesis with a
test - read the layout out of the vendor kernel (5.15.134) and compare - not a
conclusion.

**3. The port controller's supply is not ours.** This kernel registers five
regulators (`regulator-dummy`, `falcon-pmic-en`, `lg6851f-fan-power`,
`emmc_vcc`, `emmc_vqmmc`); the vendor's `mt6361_ldo27_vusb` rail - the one its
DT names `vusb` - does not exist here, so whatever powers the part on `i2c-4`
is bootloader state this kernel can neither read nor set. The vendor's own port
control is MediaTek's `rt-tcpc` stack (`rt1711_type_c_port0` in the vendor DTS,
interrupt on PMIC GPIO 45), not the mainline `hd3ss3220` driver; the HD3SS3220
node exists in the vendor DT too, and nothing in the vendor user space we read
talks to it directly.

**4. `dr_mode` in the DT is inert, and that hid the missing device-mode setup.**
`mtu3_plat.c` overrides the mode from the build config, so a
`CONFIG_USB_MTU3_GADGET=y` build is peripheral whatever the node says: two
builds whose DT said `"peripheral"` and `"otg"` both logged `dr_mode: 2`
(`USB_DR_MODE_PERIPHERAL`). E11's boot logged `dr_mode: 3` (`OTG`) because that
image's kernel was built with `CONFIG_USB_MTU3_DUAL_ROLE=y` - the only build of
the night that had a role switch at all, and a dual-role build takes its default
role from that same property. In a gadget-only build the OTG case is compiled
out, `ssusb_otg_switch_init()` never runs, `/sys/class/usb_role` stays empty,
and `switch_port_to_device()` - the only place this board's device-mode
requirements are programmed - is never reached. Patch 0009 moves that
programming into `ssusb_device_mode_program()` and calls it from
`mtu3_device_enable()`. (It lives in `mtu3_core.c` because `mtu3_dr.o` is
linked only for `CONFIG_USB_MTU3_DUAL_ROLE`; the first build failed to link
when it sat there.)

**Measured after 0009** (p25 `boot-g11.img`, sha256 `c59b78fb…`, kernel built
08:13): the controller probes as before, the gadget binds and logs `pullup D+`
at 43 s, `usb0` is up at `169.254.9.1/16`, the modem reaches its bearer and
`ping` is 0 % loss - and `/sys/class/udc/11201000.usb/state` still reads
`not attached`, with no `VID_2C7C` device on the PC. The device side is now as
far as software can take it without the CC path: the controller is in device
mode with VBUS forced, and no host has seen it.

### E13. The round that attached: the port controller was never the blocker (2026-11-16, alpha.23)

Three wrong suspects were retired by measurement, and the attach now works
end to end. Evidence: (local workstation capture).

- **The rail is on.** LDO27 `vusb` reads `0x03` (enabled) through the SPMI
  peek module on the running V5 kernel, so E12's "unpowered port controller"
  question (b) is closed: the rail was never off.
- **The port is good.** A slot-B vendor boot enumerates `VID_2C7C&PID_7006`
  on the same cable and the same PC port that our gadget-only boot
  shows nothing on, and every cold power-on shows the preloader's own
  `VID_0E8D&PID_2000` VCOM - connector, D+/D- pair and PHY all pass frames.
  The vendor's own config daemon stops its gadget a minute or so into every
  boot (`AdbAtEnable=0` -> `Stop USB`), so a vendor control boot must be
  polled from t=0 to see the window. The HD3SS3220 at 4-0047 answers
  nothing on the vendor kernel either (its `hd3ss3220_check_revision`
  read fails, `-5`, 2026-11-12 console) - the part is not populated on this
  board's wiring. **The attach does not need it: both cable types work.**
  Measured on the release image (kernel #28), each with the host enumerated
  and traffic crossing: an **A-to-C** cable (A host supplies VBUS
  unconditionally) and a **C-to-C** cable on the PC's Type-C port (the
  device's Type-C port must then present Rd, so the board carries the CC
  resistors itself rather than through the absent controller). The earlier
  C-to-C zero-event results were the pull-up bug below, not a CC failure.
- **The defect was ours, and it was threefold.** Read out of the vendor
  kernel Image (kallsyms offsets = file offset - 0x10000; the relocation
  table carries every absolute pointer):
  1. the U2 **PHY** role must be forced with the vendor's IDDIG polarity -
     `XSP_U2PHYDTM1` (u2 base+0x36c) FORCE_IDDIG set, RG_IDDIG **clear**
     for device (upstream `u2_phy_instance_set_mode` had the DEVICE and
     HOST arms swapped, so a gadget-only boot told the PHY "host" and the
     pull-up never reached the pins) - fixed by
     [0011](../../patches/kernel/0011-phy-mtk-xsphy-u2-iddig-polarity.patch);
  2. the U2 **port** role must be forced the same way in the IPPC
     (`U2 CTRL0` FORCE_IDDIG set, RG_IDDIG clear; upstream mtu3_dr.c also
     carries the inverted polarity) - fixed in 0009 v2;
  3. the **forced VBUS** bits (`U3D_MISC_CTRL` VBUS_FRC_EN|VBUS_ON) are
     cleared by `mtu3_start()`'s `mtu3_csr_init()` ("vbus detected by HW")
     after every gadget start, so 0009's writes were being wiped - 0009 v3
     re-applies the programme after csr_init.
  Each step is measured on the wire: kernel #26 (forces 1-2) still read
  `not attached`; kernel #27 (polarity fixed) read `configured` the moment
  the MISC bits were restored by hand; kernel #28 (`boot-g14`) carries all
  three and attaches from a cold boot with no hand patching.

- **The host side.** Windows 11 binds the inbox **UsbNcm** driver to the
  gadget's NCM interface unaided; the upstream `f_rndis` presents its
  control interface as Class_02/SubClass_06/Prot_00 and Windows leaves
  that instance without a driver (problem code 28) - the vendor's RNDIS
  binds only because its MediaTek `usb_net` function carries different
  descriptors. `S38usb` therefore defaults to `ncm ecm` since alpha.23
  (`V5_USB_FUNCS` still selects any set). The link is point-to-point as
  ADR-0016 requires: host APIPA, device `169.254.9.1/16`, ICMP and SSH
  both directions over the cable (0.9 ms RTT device-to-host). One host
  caveat measured: Windows puts the unidentified USB network in the Public
  profile, which drops the replies to host-initiated pings/connections
  until the profile is raised to Private - a lab-host action, recorded
  here so it is not mistaken for a device fault.

**Acceptance (2026-11-16, release image: kernel #28 `boot-g14` + alpha.23
rootfs)**: the host enumerates `0x2c7c:0x7006`, the UsbNcm adapter comes up,
`usb0` carries `169.254.9.1/16`, `ping` crosses both ways (0-1 ms) and
`ssh root@169.254.9.1` over the USB cable works - measured over **both an
A-to-C cable and a C-to-C cable into the PC's Type-C port**. The Type-C
controller itself remains unresponsive (not populated), but it is not needed
for the attach.

## Capability matrix

"Hardware" = what the SoC, PHYs and board wiring can do, ignoring software.
"V5 kernel" = the 6.18.44-v5 image as flashed (alpha.22, kernel
`6.18.44-v5 #23`).

| # | Function | Hardware | V5 kernel | V5 user space | Verdict |
|---|---|---|---|---|---|
| 1 | **NCM/RNDIS tethering network** | yes - vendor ships RNDIS on this port; NCM binds the inbox UsbNcm driver (E13) | `f_ncm`/`f_ecm`/`f_rndis` all built, UDC present, gadget attaches (E13) | `S38usb` builds `ncm ecm` and binds it from the boot chain (E13) | **works end to end** (alpha.23): host enumerates, ICMP and SSH cross the cable. NCM is the default - upstream `f_rndis` leaves Windows without a driver (E13) |
| 2 | **CDC-ECM** | yes | built | none | needs a host driver on Windows; natural for Linux/macOS hosts |
| 3 | **CDC-NCM** | yes | built | none | the modern choice for Windows 10/11; host-driver availability must be measured here |
| 4 | **ADB** (FunctionFS) | yes - vendor `adbd_usb` runs over `ffs.adb` | `F_FS` + configfs FFS built | no `adbd`, no keys | **feasible, gated by the ADR** in access.md s7, not by hardware |
| 5 | **ACM serial console** | yes | built | no getty on `/dev/ttyGS0` | easy win: a USB rescue console beside the UART |
| 6 | **Mass storage (UMS)** | yes - vendor exposes a LUN in boot mode 1 | built | none | useful for a read-only export (recovery image), not for daily work |
| 7 | **HID / printer / OBEX / EEM** | yes | one Kconfig line each | none | no use case |
| 8 | **MTP / UAC / UVC / MIDI** | yes | not in this build (MTP Android-only; UAC/UVC need SND/media) | none | not planned |
| 9 | **Host role (xHCI)** | described (xHCI + `drvbus-gpio`), VBUS sourcing unproven | not built | `usbmount` absent | out of scope until a stick/dongle is wanted |
| 10 | **Role switch (OTG)** | described (`hd3ss3220`, extcon, PMIC ID/VBUS) but the Type-C controller is **not populated** on this board's wiring (E13) | the part never answers on the vendor kernel either; the port runs in forced device mode and both A-to-C and C-to-C attach (E13) | none | **not needed for the attach** (E13): the board carries the CC resistors itself |

## Conclusion

> **2026-11-16 update:** E13 supersedes most of this section - the attach now
> works end to end (the blocker was our own kernel's role/VBUS programming,
> not the port controller, which is simply not populated). The paragraphs
> below describe the state as of the alpha.22 survey.

- **The hardware can do both functions the operator remembers, and more.**
  The MT6990 controller is an SS+ dual-role MTU3 with an endpoint count of 15
  per direction;
  the vendor firmware on this same board carries `rndis + adb + 2x acm` in one
  configfs gadget (plus ECM/NCM/mass storage selectable), and its `adbd_usb`
  is an ordinary FunctionFS consumer. Nothing in RNDIS or ADB is blocked by
  silicon, PHYs or endpoints.
- **The V5 image already carries every gadget function** - RNDIS, ECM, NCM,
  ACM, serial, mass storage and FunctionFS - plus configfs. What it lacks is
  the **controller driver** (`CONFIG_USB_MTU3`), the same single gap the
  2026-11-09 survey found. Everything else in this table is user space.
- **The controller is no longer the gap; the attach is** (E11, E12). Built in,
  it probes at 1.5 s, registers a UDC with no module, and a configfs gadget binds
  to it and asserts D+ - measured on the alpha.22 boot and again after patch
  0009, which is the first build whose controller is really in device mode with
  VBUS forced. The PC still enumerates nothing, so no USB function can be
  demonstrated end to end yet, no matter which function is built.
- **The device side is finished as far as software goes** (E12). Everything the
  controller can be told without the port controller has been told: the DT
  describes the connector, the build is gadget-only, patch 0009 programs the PHY
  modes and the forced VBUS on every device-mode start, and the UDC still reads
  `not attached`. What is left is the CC path - a part on a bus that times out
  and a rail this kernel does not own.
- **The cable is eliminated; what is left is the CC/attach path.** The
  operator's cable is C-to-C and carries data to a phone through the same PC
  port (2026-11-16), so the cable, the connector pair and the host port all
  work for a device that presents Rd. This board does not: it runs
  `dr_mode = "otg"` with `mediatek,force-vbus`, the port controller on the mux
  has no driver, and the I2C bus that controller sits on answers no address at
  all - the adapter exists since patch 0008, the bus does not (E8, E11).
  A device that never presents Rd to a DFP gets no VBUS and no data - which is
  exactly the zero-event result measured twice.

## Open items

1. **Physical attach (operator).** *Closed by E13:* the port, the cable and
   the host were named and measured - both an A-to-C data cable and a C-to-C
   cable carry the attach; the Type-C controller is unpopulated but not
   needed (the board's CC resistors do its part).
2. **The Type-C path is the blocker, and it is now two named questions**
   (E12) - *both closed by E13:* (a) the mapping question is moot for this
   purpose - the vendor kernel times out at 0x47 too, with its own driver;
   (b) the rail is on (LDO27 reads enabled over SPMI). The part is simply
   not populated on this board's wiring; the port runs in forced device
   mode over an A-to-C cable.
3. **Path B landed** (alpha.22, p25 `boot-g8.img`): `CONFIG_USB_MTU3=y` +
   `CONFIG_USB_MTU3_GADGET=y` in the shared fragment plus patch 0008; no DTS
   change was needed for the gadget-only build ([usb-net.md](usb-net.md) E4).
   Since 2026-11-16 the DTS carries the connector node and says device mode
   (patch 0010), and the tree's kernel is gadget-only - `CONFIG_USB_MTU3_DUAL_ROLE`
   was what alpha.22's p25 was built with, and it is what made `dr_mode` decide a
   role at all (E12).
4. **ADB decision:** an ADR per [access.md](../access.md) section 7, then a
   dev-only `adbd` build (AOSP `adbd` for aarch64 Linux, or an alternative),
   authorised keys, and the prod assertion test.
5. **RNDIS vs NCM:** *decided by E13* - NCM is the default. The lab Windows
   host binds the inbox UsbNcm driver unaided, while the upstream f_rndis
   interface (Class_02/SubClass_06/Prot_00) gets no driver (code 28).
   `V5_USB_FUNCS` keeps every other set selectable.
6. **Throughput:** unmeasured. The vendor's path uses its own HWNAT-capable
   module (E6); V5 would use upstream functions and should be measured, not
   assumed.
7. **Rootfs integration:** one `/etc/rc.d/S` script that brings the gadget up
   when `/sys/class/udc` is non-empty (and does nothing when it is empty), a
   `getty` on `/dev/ttyGS0` if the ACM console is wanted, and a decision on
   whether the USB network is a management path or a lab convenience - that is
   the P6.5 security question, not a driver question.
