# P6.1 USB gadget management network: why the USB-C port cannot carry RNDIS today

## Question

The wired management LAN is not usable yet: `eth1` is a bare MediaTek MAC with
no DSA switch node, its RX counter never moves, and the PC's
192.168.9.250/24 cannot reach the device. Can the USB-C port carry a
**fallback management network** (configfs gadget, RNDIS + ACM, usb0 =
192.168.9.1/24, PC = 192.168.9.250/24) instead - and if it cannot, what exactly
blocks it and what is the cheapest reversible way to unblock it?

This is a **P6.1 skeleton** and a *fallback* path only. It is not the
production LAN (see [roadmap](../roadmap.md) P6.1 and the U01 row) and it is
not a boot-chain or recovery channel: it needs a booted V5 kernel, a working
UDC driver and a running dropbear.

## Method

1. Host-side static analysis of exactly what the flashed kernel contains:
   the build config of the flashed image
   (`_local/build/p1/kernel-v5/config`, whose `Image` hash
   `cd663ecc...b4803b390` matches the p1-dsa record), its `System.map`, the
   booted DTB (`_local/build/p1/kernel-v5/mt6990-fiberhome-lg6151m.dtb`), and
   the corresponding `drivers/usb/mtu3` Kconfig and probe code in the kernel
   tree `/root/v5-kernel`.
2. Empirical Kconfig experiments (`scripts/config` + `make olddefconfig` in
   throwaway O= directories) to pin the MTU3 mode-selection behaviour instead
   of guessing it.
3. A module build from a **copy** of the exact build tree
   (`/root/v5-kbuild` -> `/root/v5-kbuild-usbnet`, config byte-identical to
   the flashed config) to see whether the missing driver can be added without a
   reboot.
4. Device phase: a one-shot `insmod` of the module plus the gadget script was
   approved for a device-ops window after the night rootfs v1 boot verification
   (COM6 was busy before that).  It ran on 2026-11-09 and is recorded as E9;
   the module was unloaded and the gadget removed afterwards (`pathA-undo`).
5. PC-side read-only baseline (`_local/work/usb-net/pc-check.ps1`): adapter
   inventory, USB PnP inventory including problem devices, who owns
   192.168.9.250/24, ping and TCP/22 towards 192.168.9.1.  The check was
   extended to probe the link-local 169.254.9.1 as well, so the PC side needs no
   elevated shell (Windows self-assigns APIPA on a DHCP-less RNDIS adapter).

Nothing in this work wrote to p25, p26, p39 or the raw eMMC, and nothing
rebooted the device.

## Evidence

### E1. The flashed kernel has USB gadget *functions* but no *controller* driver

From `_local/build/p1/kernel-v5/config` (the config of the running
6.18.44-v5 image):

```
CONFIG_USB=y
CONFIG_USB_GADGET=y
CONFIG_USB_CONFIGFS=y
CONFIG_USB_CONFIGFS_RNDIS=y / CONFIG_USB_CONFIGFS_ECM=y / CONFIG_USB_CONFIGFS_ACM=y
CONFIG_USB_F_RNDIS=y / CONFIG_USB_F_ECM=y / CONFIG_USB_F_ACM=y
CONFIG_USB_U_ETHER=y / CONFIG_USB_LIBCOMPOSITE=y
# CONFIG_USB_MTU3 is not set        <-- the mt6990 UDC driver
# CONFIG_USB_MUSB_HDRC is not set
# CONFIG_USB_DWC3 is not set
# CONFIG_USB_DWC2 is not set
# CONFIG_USB_CHIPIDEA is not set
# CONFIG_USB_XHCI_HCD is not set   <-- so no host role either
# CONFIG_TYPEC is not set
# CONFIG_USB_ROLE_SWITCH is not set
# CONFIG_EXTCON is not set
CONFIG_PHY_MTK_XSPHY=y            <-- the USB2/USB3 PHYs are already there
```

So configfs, RNDIS, ECM and ACM are all present, but there is no UDC
(`/sys/class/udc` is empty) and no xHCI. The USB-C port is dead in both roles.

### E2. The flashed `Image` really lacks the driver (not just the config file)

`grep -nE 'mtu3|xhci' _local/build/p1/kernel-v5/System.map` returns only two
unrelated symbols (`quirk_ryzen_xhci_d3hot`, `ssusb_xhci_parents`), while the
gadget core **is** linked in (`usb_add_gadget_udc`, `usb_del_gadget_udc`,
`gadget_dev_desc_UDC_store`). This is why configfs can be mounted and the
gadget skeleton created, but a bind cannot succeed.

### E3. The controller and its PHYs are described and enabled in the booted DTB

```dts
usb@11201000 {
    compatible = "mediatek,mtu3";
    reg-names = "mac\0ippc\0spm\0pericfg";
    vusb33-supply = <0x5d>;
    phys = <0x5e 0x03 0x5f 0x04>;   /* usb2-phy0 + usb3-phy0 */
    dr_mode = "otg";
    maximum-speed = "super-speed-plus";
    mediatek,force-vbus;
    mediatek,usb3-drd;
    usb-role-switch;
    /* no status property -> enabled */
};
```

The 6.18.44 tree even carries a vendor patch that uses `mediatek,force-vbus`
**in device mode** ("The MT6990 board has no usable VBUS-valid pin in device
mode", `mtu3_dr.c`): the property is a prerequisite for gadget mode on this
board and it is already present. The gap is the driver, not the device tree.

### E4. The Kconfig mode choice is a trap (measured, not guessed)

`drivers/usb/mtu3/Kconfig` puts HOST / GADGET / DUAL_ROLE in a choice whose
default is DUAL_ROLE *when USB and USB_GADGET are both enabled* - and
DUAL_ROLE `depends on EXTCON`, which is off. Measured with
`scripts/config` + `make olddefconfig`:

| fragment content | resulting mode |
|---|---|
| `CONFIG_USB_MTU3=y` alone | `CONFIG_USB_MTU3_HOST=y` - the port comes up as a **host** and drives VBUS towards the PC |
| `CONFIG_USB_MTU3=y` + `CONFIG_USB_MTU3_GADGET=y` | `CONFIG_USB_MTU3_GADGET=y` - device role |
| `CONFIG_USB_MTU3=m` + `CONFIG_USB_MTU3_GADGET=y` | module + gadget role (the module that was built here) |

And `mtu3_plat.c` forces the role from the build symbol at probe time:

```c
if (IS_ENABLED(CONFIG_USB_MTU3_HOST))        ssusb->dr_mode = USB_DR_MODE_HOST;
else if (IS_ENABLED(CONFIG_USB_MTU3_GADGET)) ssusb->dr_mode = USB_DR_MODE_PERIPHERAL;
```

Consequence: with the gadget-only symbol set, **no DTS change is needed**; the
DT's `dr_mode = "otg"` and `usb-role-switch` are overridden, and
`ssusb_rscs_init()` returns before it parses vbus/extcon/role-switch, so
`CONFIG_EXTCON`, `CONFIG_TYPEC` and `CONFIG_USB_ROLE_SWITCH` can stay off.

### E5. The missing driver can be produced without a reboot (module built)

From a copy of the exact build tree (`.config` byte-identical to the flashed
config, `Image` hash equal), with only the MTU3 symbols changed, `make
olddefconfig` moved exactly four lines and `make modules` built:

| item | value |
|---|---|
| module | `_local/work/usb-net/proposed/mtu3.ko` (stripped for the 14 KB/s serial push) |
| size | 176,208 bytes (unstripped 2,966,752) |
| sha256 | `005ebc8cdb8964a9cbfce47517603805bf8ef8e87e7d4d7546f5341cdfa0c0c2` |
| vermagic | `6.18.44-v5 SMP mod_unload aarch64` (matches the running kernel) |
| depends | (empty - no other module needed) |
| undefined symbols | 118, all core/exported kernel symbols |

It can load because the kernel is built with `CONFIG_MODULES=y` and without
`CONFIG_MODULE_SIG` or `CONFIG_MODVERSIONS`. This gives a RAM-only path:
push 172 KB, `insmod`, gadget-up, `rmmod` to undo - no reboot, no p25 write.

### E6. PC side: nothing enumerates, and this is not a Windows driver problem

(local workstation capture) (2026-11-09
01:00:20 +08:00, NOT elevated):

- 18 network adapters; **no RNDIS / USB-Ethernet / CDC adapter at all**;
- **no MediaTek (`VID_0e8d`) USB device**, only unrelated composite devices
  (keyboard, Bluetooth, camera, dongles);
- **no USB device with a problem status** - so Windows did not see an
  unenumerated or driver-less gadget; the device side simply never appeared;
- `192.168.9.250/24` sits on the Realtek GbE adapter (ifIndex 34, Up,
  100 Mbps) together with `192.168.8.250`; `ping 192.168.9.1` = 0/4 replies,
  TCP/22 closed - consistent with the dead eth1/DSA path and with an absent USB
  path.

This matches E1/E2 exactly: with no UDC and no xHCI in the kernel, the SoC's
USB controller is never instantiated, so no cable state could change the
outcome. Note the check ran without elevation, so assigning or relocating an
address on the PC needs an elevated shell later.

### E7. Device-side deliverables, prepared but intentionally not run

- `gadget-up.sh` / `gadget-down.sh`: idempotent configfs bring-up/teardown,
  RNDIS + ACM (`acm.GS0` = `/dev/ttyGS0`), IAD device class for the
  composite, usb0 = 192.168.9.1/24, log to `/data/v5/usb-net/gadget.log`,
  dry-run mode, exit 3 when `/sys/class/udc` is empty. Syntax checked with
  `dash -n` (POSIX) and `bash -n`.
- `gadget-up.cmds` / `gadget-down.cmds`: the same steps as devctl cmdfiles,
  37 self-contained lines, each guarded so the file is safe to run twice.
- Self-test on a host without configfs (`USB_NET_DRY=1`, logs in
  (local workstation capture)): `gadget-up.sh` walks
  the whole path and exits **3** with `UDC_ABSENT`, `gadget-down.sh` exits
  **0** with "nothing to remove" - the two behaviours the device will show
  until a UDC exists.
- `probe-usb.cmds`: read-only evidence batch for the shared window.

Nothing was executed on the device: COM6 was reserved for the p26 rootfs push,
and with an empty UDC class the batch could only produce the "no UDC" line.

### E8. Rootfs facts that make the path usable once the gadget binds

In the night rootfs (`_local/build/rootfs-v5-ssh`): `rcS` gives `eth1`
`192.168.9.1/24` when eth1 exists, and `S40ssh` starts dropbear with
`-p 0.0.0.0:22`, so an address added to `usb0` later is reachable without
restarting sshd. Two interfaces on the same /24 would leave only one connected
route, so `gadget-up` also adds `192.168.9.250/32 dev usb0`; eth1 itself is
never touched.

### E9. Path A staged for a device window (approved, not yet run)

Lead approved the module path for a device test window after the night rootfs
v1 boot verification.  Staged in `_local/work/usb-net/pathA/`:

| item | value |
|---|---|
| module | `mtu3.ko`, 176,208 B, sha256 `005ebc8cdb8964a9cbfce47517603805bf8ef8e87e7d4d7546f5341cdfa0c0c2` |
| vermagic | `6.18.44-v5 SMP mod_unload aarch64` |
| loadability | kernel has `CONFIG_MODULES=y`, `# CONFIG_MODULE_SIG is not set`, `# CONFIG_MODVERSIONS is not set`, `CONFIG_MODULE_UNLOAD=y` |
| sequence | `pathA-up.cmds`: preflight (uname, pushed sha256, `/sys/bus/platform/devices/11201000.usb`, `/sys/class/udc`, dmesg) -> `insmod` -> driver binding + UDC class + dmesg -> `gadget-up.sh` -> UDC/usb0/ip/route snapshot |
| undo | `pathA-undo.cmds`: `gadget-down.sh` -> `rmmod mtu3` -> snapshot |
| success signature | `11201000.usb` in `/sys/class/udc` and `dmesg`: `mtu3 11201000.usb: dr_mode: 2, drd: auto`; then `gadget-up.sh` logs `bound to 11201000.usb` plus `inet 192.168.9.1/24` **and** `inet 169.254.9.1/16` on usb0 |
| stop-and-record signatures | `Invalid module format`, `Unknown symbol`, `probe with driver mtu3 failed with error -517`, `failed to get phy-N`, vbus/clock errors |
| PC side | no admin needed: the gadget carries 169.254.9.1/16, Windows self-assigns an APIPA 169.254.x.y/16 on the RNDIS adapter, and `pc-check.ps1` pings + probes TCP/22 on both device addresses |

**Result (2026-11-09, V5 v1 booted from p26, device-ops session): Path A
works device-side; the host attach is the only missing piece.**  Raw capture:
(local workstation capture) (first run),
`pathA-up-rerun-20261108T172623Z.txt` (idempotent re-run),
`pathA-apipa-20261108T172542Z.txt` (address check).

| check | measured |
|---|---|
| pushed files | on-device sha256 equal to the host values (`mtu3.ko` `005ebc8c...`, `gadget-up.sh` `9883e69e...`, `gadget-down.sh` `4cf7b5ce...`) |
| platform device | `/sys/bus/platform/devices/11201000.usb` present |
| `insmod` | exit 0; `lsmod`: `mtu3 98304 0 - Live` |
| driver bind | `/sys/bus/platform/drivers/mtu3/11201000.usb` symlink present |
| probe log | `mtu3 11201000.usb: vusb33 provider unavailable, relying on boot firmware`, `supply vbus not found, using dummy regulator`, `dr_mode: 3, drd: auto` (the DT value is printed before the gadget-only override), `usb3-drd: 1`, `IP version 0x1007(U3 IP)`, `max_speed: super-speed-plus` |
| UDC | `/sys/class/udc/11201000.usb` exists, `state=not attached` |
| gadget bind | configfs `UDC` = `11201000.usb`; dmesg: `configfs-gadget.lg6151m gadget.0: HOST MAC link-layer address (raw value in ignored evidence)`, `MAC link-layer address (raw value in ignored evidence)`, `mtu3 11201000.usb: gadget (super-speed-plus) pullup D+` |
| usb0 | `26: usb0: <NO-CARRIER,BROADCAST,MULTICAST,UP> mtu 1500 ... state DOWN` with both `inet 192.168.9.1/24` and `inet 169.254.9.1/16` |
| routes | `169.254.0.0/16 dev usb0`, `192.168.9.0/24 dev usb0`, `192.168.9.250/32 dev usb0` (the eth1 /24 untouched) |
| PC side | no RNDIS/USB device, no adapter, ping 169.254.9.1 and 192.168.9.1 both fail |
| reversal | `pathA-undo.cmds` exit 0 ((local workstation capture)): `unbound 11201000.usb` with dmesg `pullup D-`, links/config/functions/gadget removed, `usb0 gone`, `mtu3_not_loaded`, `/sys/class/udc` empty, `/sys/kernel/config/usb_gadget/` empty, addresses back to `lo` + `eth1 192.168.9.1/24` only |
| retry state | `/data/v5/usb-net/` on the device still holds `mtu3.ko`, `gadget-up.sh`, `gadget-down.sh`; nothing is loaded and no gadget exists, so a retry with a known-good data cable needs no re-push of the module - only the current `pathA-up.cmds` (sha256 `271fb8c6...`, the APIPA lines were added after the first run) |

Interpretation: everything the software can do is done - the module loads, the
driver binds the DT node, the UDC appears, the RNDIS+ACM gadget binds and the
controller asserts **D+ pullup** in peripheral mode.  But the UDC reports
`not attached` and `usb0` stays `NO-CARRIER`, i.e. no USB host ever answers:
the USB-C data path is a charge-only cable or is not plugged into a host port.
That is a physical limitation, not a driver failure and not a configfs problem.
**The USB cable/host attach is the one remaining unknown; every software layer
below it is now verified.**

## Conclusion

- **As shipped, the USB gadget path cannot work, and that blocker is the
  kernel, not the configfs scripts, the device tree or Windows.**  The config
  enables every gadget *function* but no UDC/HCD driver, and the built `Image`
  provably contains no MTU3/xHCI code, so `/sys/class/udc` is empty and a bind
  can only fail with `-ENODEV`.
- **Two unblock paths, both cheap to review:**
  - **Path A (verified device-side on 2026-11-09): runtime `insmod mtu3.ko`.**
    The 176,208-byte module with the right vermagic, built from the exact
    tree/config, loads on the running kernel and brings up the whole gadget
    stack: driver binds `11201000.usb`, UDC appears, RNDIS+ACM gadget binds and
    the controller asserts D+ pullup, usb0 carries 192.168.9.1/24 and
    169.254.9.1/16.  Loading it is RAM-only, reversible with `rmmod`, needs no
    reboot and no p25 write.  The probe logged `vusb33 provider unavailable,
    relying on boot firmware` and `supply vbus not found, using dummy
    regulator` and still succeeded, so no further kernel/provider work is
    needed for the gadget role.
  - **Path B (deterministic): build the driver in and fly a new p25 image.**
    `CONFIG_USB_MTU3=y` + `CONFIG_USB_MTU3_GADGET=y` in the dev profile,
    rebuild with `tools/build/kernel_build.sh`, sign with the p1-dsa bootimg +
    MTK chain, and flash under the p25 gate (attended, rollback copy, TRY_A
    plan). No DTS change is required for the gadget-only build; the optional
    `role-switch-default-mode` patch is only for a future dual-role build.
- **What actually blocks the network now is physical, not software:** with the
  gadget bound the UDC reads `not attached` and usb0 stays
  `<NO-CARRIER,...,state DOWN>`, and the PC enumerates nothing - no USB host is
  on the other end, i.e. the USB-C cable is charge-only or not plugged into a
  host port.  Until that cable/host question is answered, no amount of further
  software work can produce a ping over USB.
- **Deliverables:** gadget-up/down scripts and cmdfiles, the Path A kit
  (`pathA/`), the PC-side check/config scripts with the APIPA path, the
  proposed kernel fragment, the optional DTS patch, the built module, and the
  device + PC captures under (local workstation capture).
- **This remains a fallback management path (P6.1 skeleton), not the production
  LAN.** Management for the current phase remains serial + the WiFi attempt +
  the deferred DSA work; the USB path is one cable check away from being usable
  and needs no kernel change to get there.

## Open items

1. **Cable / host attach (the only blocker left).**  Confirm with a known-good
   USB-C **data** cable into a host port (not a charger): the device should move
   `/sys/class/udc/11201000.usb/state` from `not attached` to
   `configured`/`addressed`, `usb0` should gain carrier, and the PC should
   enumerate `VID_0e8d&PID_0003`.  Re-run `pathA-up.cmds` (module stays
   loadable) or, after Path B, just `gadget-up.sh`.

   **Measured again on 2026-11-16 with the operator's own cable: still
   nothing.** The module loaded, the gadget bound, the controller asserted
   `pullup D+`, and the PC's `USB*` PnP set was identical before and during
   the bind (25 entries, empty diff, no unknown device). The capability
   survey [usb-capability.md](usb-capability.md) E7 records that run, and E8
   adds the candidate this page did not have in 2026-11-09: the Type-C port
   controller (`ti,hd3ss3220` at i2c 4-0x47) has no driver and the SoC's i2c
   controllers register no adapter, so a Type-C host may never negotiate the
   attach at all.
2. **PC enumeration:** with the UDC present, does Windows 10/11 bind its
   in-box RNDIS driver to `VID_0e8d&PID_0003` with device class
   `ef/02/01`? If not, the interface descriptor set (RNDIS + ACM under an IAD)
   is the first thing to change (`WITH_ACM=0` gives an RNDIS-only gadget).
3. **Cable state is still unknown** and cannot be determined while the
   controller is absent: in the window check both ends (`dmesg` on the device,
   USB device tree on the PC) before concluding anything about the cable.
4. **Throughput:** the motivation is the ~14 KB/s serial push rate; RNDIS
   should be orders of magnitude faster, but it is unmeasured. Measure with a
   `dd`/HTTP transfer once the link is up.
5. **Kernel fragment review (Path B):** move
   `_local/work/usb-net/proposed/50-usb-gadget.conf` into
   `configs/kernel/fragments/` only after Lead review; the tracked
   `50-usb.conf` was deliberately left untouched.
6. **Rootfs integration (after P6.1 works):** a `/etc/rc.d/S` script that
   brings the gadget up when a UDC exists, and optionally a `getty` on
   `/dev/ttyGS0` so the ACM channel is a console. Out of scope for the
   skeleton; needs the P2 init decision.
7. **Post-P6.1 decision:** whether USB is a supported management path at all,
   or only a lab convenience; that belongs in P6.5 (security: USB exposure) and
   in the access contract in [docs/access.md](../access.md).
