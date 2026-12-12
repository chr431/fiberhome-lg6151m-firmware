# The case register: every physical name, where it is, and what it does

> **The name and the physical position of every row below are constants.**
> They describe the object a hand can touch, and the object does not
> change with a build. The function column is the opposite: it must equal
> what the box does *now*, and "no function" is a complete and honest
> answer. A row whose function drifts is a defect in this page; a row whose
> name or position changes is a claim that the case changed, and that needs
> an ADR and this page in the same change.
>
> The set is the case, not the silicon: the serial console is inside the
> chassis and is deliberately **not** in this register. Neither are the
> PMIC's isink LEDs or the LCD backlight channel, which no case lamp uses.

## 1. Why this page exists

Position claims used to be scattered and several were wrong: the WAN lamp
was called "the top panel's lamp" although it sits on the front panel, the
two device-tree keys were called "front-panel keys" although one is on the
bottom edge and one on the back, and the wired jacks were ordered by "the
front panel" although they are on the back. All are fixed here and in the
pages that carried them (section 4). A single register is also what a later change
reads before it renames anything: `LED-WAN` and `LAN1/WAN` mean one thing,
and this page is where that meaning is pinned.

## 2. The register

Names are the stable tokens this repository uses in code, commits and
evidence. `Physical position` is frozen; `Function` is what the box does
today, and where a function is absent the cell says so plainly. The last
column names the control channel and the file that proves the claim.

The operator's names map one to one, so a conversation in Chinese and a row
here are the same object: WAN 指示灯 = `LED-WAN`, 5G 指示灯 = `LED-5G`,
4G 指示灯 = `LED-4G`, WiFi 指示灯 = `LED-WIFI`, 电源指示灯 = `LED-PWR`;
SIM 卡槽 = `SIM`, USB-C 接口 = `USB-C`, reset 按键 = `RESET`; POWER 按钮 =
`POWER`, WPS 按钮 = `WPS`, LAN1/WAN 网口 = `LAN1/WAN`, LAN2 网口 = `LAN2`,
DC 电源口 = `DC`.
### 2.1 Front panel, top to bottom: five lamps

<!-- BOARD-IO:FRONT -->
| # | Name | Physical position | Function | Control / what proves it |
|---:|---|---|---|---|
| 1 | `LED-WAN` | front panel, lamp 1 of 5 (top) | Wired-uplink lamp. Lit only while the wire is the winning egress **and** the arbiter's first-hop probe answers (`network.path` = `ethernet`/`wire`/`split` and `network.wire_probe` = `up`). Dark on a cellular-only path, on a down or unknown probe, and when V5 holds no fact. **Not a link light**: a cable with no WAN session leaves it dark, and a lit lamp does not prove the internet works. | `gpio-leds` node `5g_evb_voice` (pio 16; the vendor table's GPIO 292), driven every 2 s with a read-back - `src/lg6151m-led/lg6151m-led.c`, `src/lg6151m-led/lg6151m-led_core.c` |
| 2 | `LED-5G` | front panel, lamp 2 of 5 | Cellular data-plane and quality lamp, tri-colour. **Red** = no data plane (SIM `absent`/`locked`, or no bearer address). **Green/amber** = the quality of an online link whose AcT names NR (`modem.act` >= 11). **Dark** = no reading. Not a 5G-radio status: red is drawn on **both** signal lamps, and the quality colour appears on only one of them - the one `modem.act` names. | `lg6851f:5g-good` pio 199 green, `lg6851f:5g-bad` pio 197 orange, `lg6851f:5g-fair` pio 198 red. The DT names are historical; `v5led` maps logical amber to the orange channel - `board/lg6151m/mt6990-fiberhome-lg6151m.dts`, `src/lg6151m-led/lg6151m-led.c` |
| 3 | `LED-4G` | front panel, lamp 3 of 5 | The same claim as `LED-5G`, for a link whose AcT is not NR (`modem.act` < 11): red = no data plane, green/amber = quality of the online link, dark = no reading. Red is drawn on both signal lamps at once, so a red panel names no technology on purpose. | `lg6851f:4g-good` pio 194 green, `lg6851f:4g-fair` pio 195 orange, `lg6851f:4g-bad` pio 196 red - `board/lg6151m/mt6990-fiberhome-lg6151m.dts`, `src/lg6151m-led/lg6151m-led.c` |
| 4 | `LED-WIFI` | front panel, lamp 4 of 5 | The AP's lamp, and nothing else. **Lit while the AP serves**: the health plane's `wifi.ap` verdict is `ok` (every BSS hostapd serves answers `state=ENABLED`), or, where the plane is silent - no verdict yet, or the prober has not answered - the AP netdev (`ap-mld0`) is IFF_UP. **Dark when `wifi.ap` is `down`, or when there is no verdict and no AP.** Whatever the uplink does: a box whose card is out, or whose wire is down, still serves its WiFi clients and the lamp stays lit. **Not a fault beacon** since 2026-12-01 - it blinked on `health.overall down` before, one toggle per 2 s pass, and a card pulled on a wire-served box read as a WiFi fault; a fault is read on the lamp that owns it (no data plane is red on `LED-4G` and `LED-5G`) or in the GUI. | `lg6851f:wifi` (pio 191) + `health.check.wifi.ap` + `/sys/class/net/ap-mld0/flags` - `src/lg6151m-led/lg6151m-led.c`, `src/lg6151m-led/lg6151m-led_core.c` |
| 5 | `LED-PWR` | front panel, lamp 5 of 5 (bottom of the column) | Power-presence lamp with **no V5 function and no identified channel**: neither device tree has a node for it, `v5led` does not drive it, and no fact on the bus describes it. Whether it is hardwired to a rail or driven by the PMIC is unmeasured. The three unused stock `5g_evb_*` channels (`sim`, `wifi_mesh`, `net_mode`) are candidates that no measurement has tied to this lamp. | no channel by design of this register: the absence is checked against `board/lg6151m/mt6990-fiberhome-lg6151m.dts` and `src/lg6151m-led/lg6151m-led.c` |
<!-- /BOARD-IO:FRONT -->

### 2.2 Bottom edge: three connectors

The three are on the bottom edge. This register does **not** order them left
to right, because the case does not print that order and nobody has recorded
it; an invented order is worse than an open field.

<!-- BOARD-IO:BOTTOM -->
| # | Name | Physical position | Function | Control / what proves it |
|---:|---|---|---|---|
| 6 | `SIM` | bottom edge | The modem's SIM slot. The card is the cellular identity: `v5modemd` asks `AT+CPIN?` every keep pass and publishes `modem.sim` (`ready`/`absent`/`locked`/`unknown`). A card that is out or locked reds both signal lamps at once, ahead of any stale bearer (a pulled card leaves `wwan0`'s old address in place). The supervised redial (`v5modem-up.sh`, at most 6 an hour) rebuilds the bearer when the modem allows it; re-inserting a card at runtime is not a tested gesture. | `AT+CPIN?` on the AT channel, `modem.sim` on the bus - `src/lg6151m-modemd/lg6151m-modemd.c`, `src/lg6151m-modemd/modemd_query.h`, `src/lg6151m-led/lg6151m-led_core.c` |
| 7 | `USB-C` | bottom edge | Device-mode LAN + OOB link. Early in boot `S18usb` binds one gadget (`ncm ecm` by default) and `usb0` carries `169.254.9.1/16` protected by one nft zone (`usb`) (ICMP and key-only SSH). Once `S35lan` establishes `br-lan`, `v5usb-apply.sh` reads `/data/v5/etc/usb.conf` (`lan_bridge=1` by default) and bridges `usb0` onto `br-lan` (LAN DHCP, Web UI, SSH, 5G NAT); turning Type-C LAN off in Web UI (`lan_bridge=0`) or a missing bridge keeps `usb0` in OOB mode. Host role is not claimed, ADB is a separate decision, and the jack is **not** a power input. | `S18usb` (UDC, `V5_USB_FUNCS`), `v5usb-apply.sh` (`S35lan`, `/data/v5/etc/usb.conf`), `configs/net/nft.json` zone `usb` - `rootfs/etc/rc.d/S18usb`, `rootfs/usr/sbin/v5usb-apply.sh`, `docs/adr/0016-usb-device-mode.md` |
| 8 | `RESET` | bottom edge, recessed hole (needs a pin) | **Runtime factory reset:** hold >= 10 s (`v5keyd` asks `v5reset request --yes`); while held (`>= 1 s`), `LED-5G` + `LED-4G` slow-blink **red**, holding **steady red** once armed before soft-rebooting to wipe allowlisted `/data/v5` state. Short press (`ack`) lights `LED-WIFI` alone; `stuck` (already held at daemon start) holds **steady red** without resetting; `refused` alternates red/orange. **Early-boot factory reset:** held >= 5 s during `S08v5reset` (`v5keyd --boot-check`), slow-blinks `LED-5G` + `LED-4G` **red** while held, then **fast-flashes red 3 times** when triggered and executes `v5reset` before any service reads `/data`. Never touches p25/p26/p39, bootctrl or logs. | pio 110, `KEY_RESTART`, `v5keyd`, `S08v5reset` - `src/lg6151m-keyd/lg6151m-keyd.c`, `src/lg6151m-keyd/key_core.h`, `src/lg6151m-led/lg6151m-led_core.c`, `rootfs/etc/rc.d/S08v5reset`, `docs/adr/0043-reset-key.md` |
<!-- /BOARD-IO:BOTTOM -->

### 2.3 Back panel, top to bottom: five items

<!-- BOARD-IO:BACK -->
| # | Name | Physical position | Function | Control / what proves it |
|---:|---|---|---|---|
| 9 | `POWER` | back panel, item 1 of 5 (top) | **Held 4 s it shuts the box down cleanly** - `poweroff`: init stops the system and the PMIC removes power. A short press does nothing. In the image since `5.0.0-alpha.40.dev.1` (2026-11-28); `alpha.39` gives it no function. The key is the MT6361 PMIC's `PWRKEY` pin, and the rest is the PMIC's own: held on a running box past about 8 s it is a hard cut, whatever V5 is doing; held about 3 s while the box is off, it powers the box on. [ADR-0044](../adr/0044-power-key.md) | `src/lg6151m-pmic/mt6361-pwrkey.c` (bit 4 of MT6361 `0x0c0`, 0 = pressed, polled) -> `KEY_POWER` -> `src/lg6151m-keyd/lg6151m-keyd.c` (`--power-hold-ms`, 4000) -> `/bin/poweroff`; `rootfs/etc/rc.d/S06v5pmic` loads the driver and its SPMI controller at boot; the press from `/data`: (local workstation capture), from the image: (local workstation capture) |
| 10 | `WPS` | back panel, item 2 of 5 | **Boot-time physical slot switch (ADR-0050).** Held >= 5 s during early boot (`S08v5reset` -> `v5keyd --boot-check`), slow-blinks `LED-5G` + `LED-4G` **green** while held, switches `bootctrl` to the peer V5 slot via `v5slot switch <peer> --yes`, **fast-flashes `LED-5G` + `LED-4G` green 3 times** to signal release, and reboots into the peer slot. No runtime function and no hostapd WPS (`wps_state` absent); pressing it while booted does nothing. | pio 1, `KEY_WPS_BUTTON`, `v5keyd --boot-check` - `src/lg6151m-keyd/lg6151m-keyd.c`, `rootfs/etc/rc.d/S08v5reset`, `docs/adr/0050-dual-v5-ab-slots.md` |
| 11 | `LAN1/WAN` | back panel, item 3 of 5, 2.5G jack | The uplink jack - V5's WAN. `eth1` (RTL8221B, 2.5G), owned by `S36wan` alone: configured from `/data/v5/etc/wan.env` (`static`/`dhcp`/`none`); with no document the port stays up and unaddressed. Never a `br-lan` member, so the case's `LAN1` label is **not** a LAN role in V5: no LAN client, DHCP lease or GUI reaches the box through this jack. It is the jack `LED-WAN` reports on. | `eth1`, PHY id `0x001cc849` - `rootfs/etc/rc.d/S36wan`, `docs/reference/board-facts.md` section 6 |
| 12 | `LAN2` | back panel, item 4 of 5, 1G jack | The LAN jack - the wired management and client side. `eth0` (RTL8211F, 1G), the only wired `br-lan` member: DHCP server for clients, the GUI, key-only SSH, and the firewall's management side. A 1G link; the 2.5G jack above it is not a LAN port in V5. | `eth0`, PHY id `0x001cc916` - `rootfs/etc/rc.d/S35lan`, `docs/reference/board-facts.md` section 6 |
| 13 | `DC` | back panel, item 5 of 5 (bottom) | The DC power input - the box's supply. No V5 code reads or controls it, and the voltage and current are not recorded in this repository. It is the input the box is powered from; the `USB-C` jack is not claimed as one. | no software path; the case is the evidence for the jack, and no file in the tree names its rating |
<!-- /BOARD-IO:BACK -->

## 3. What this register refuses to claim

An open field is recorded as open, not filled with the likeliest answer:

| Open field | State | What would close it |
|---|---|---|
| `LED-PWR`'s control path | no DT node, no driver, no fact | a bench probe of the three unused stock channels while the box is powered, or the schematic |
| `POWER`'s hardware path | closed 2026-11-27: the case key is the MT6361 `PWRKEY`, read through SPMI on a running box | - |
| which pad the `RESET` hole is on | the DT names pio 110 and keeps the EVB's pio 6 | the press probe in the [reset runbook](../runbooks/reset-key.md) step 1 |
| the left-to-right order of the bottom three | not recorded | reading it off the case |
| the `DC` jack's voltage and current | not recorded in the tree | the label on the supplied adapter, recorded with the model |
| whether `5g_evb_sim`, `5g_evb_wifi_mesh`, `5g_evb_net_mode` are wired at all | no case lamp is left for them; unmeasured | the same bench probe as `LED-PWR` |

## 4. What this corrected (2026-11-27)

Position claims that were wrong, and the pages that carried them:

| Was | Is | Where it was fixed |
|---|---|---|
| the WAN lamp was "the top panel's wired-egress lamp" | it is the front panel's top lamp (`LED-WAN`) | [board-facts](board-facts.md) 4, [health-plane](../archive/reference/health-plane.md) 7, [hw-surface-bringup](../investigations/hw-surface-bringup.md) 2, `src/lg6151m-led/lg6151m-led.c`, `src/lg6151m-led/lg6151m-led_core.h` |
| the two device-tree keys were "front-panel keys" | `RESET` is on the bottom edge, `WPS` on the back panel | [board-facts](board-facts.md) 4.1, `configs/kernel/fragments/60-hwmon.conf`, [config-matrix](config-matrix.md) |
| "four LAN ports" were ordered by "the front panel" | this board has no switch, and its LAN jacks are on the back panel | [dsa-an8855](../investigations/dsa-an8855.md) E3, Risks, Open questions |
| the front panel was "eleven GPIO LEDs" | it is **five lamps**; eleven channels exist in the DT, eight of which drive four of the lamps | `src/lg6151m-led/lg6151m-led_core.h`, [hw-surface-bringup](../investigations/hw-surface-bringup.md) 1 |
| `LED-WIFI` blinked "at 1 Hz" | it did, at one toggle per 2 s pass (a 4 s period), while `health.overall` was `down` - until 2026-12-01, when the lamp stopped being the panel's beacon and the blink with it | [health-plane](../archive/reference/health-plane.md) 7, [hw-surface-bringup](../investigations/hw-surface-bringup.md) 2, `src/lg6151m-led/lg6151m-led_core.h` |
| the hold bar lit "one lamp per second" | one **channel** per 2 s pass, six at most | `src/lg6151m-keyd/key_core.h`, `src/lg6151m-led/lg6151m-led_core.h` |

Dated release notes keep their original wording (they are records of what
was believed then); `alpha.11` and `alpha.12` say "top 2.5G = `eth0`", which
never became true - the DT kept `eth0` on the 1G jack and the roles were
assigned on top of it. This register is the current truth; those pages are
not.

## 5. How it stays true

- `tests/unit/test_board_io_registry.py` parses the three tables, pins the
  thirteen name/position pairs by digest, and fails on any rename, reorder or
  position edit that is not made with the test. It also proves the claims against
  the tree: nothing reads `KEY_WPS_BUTTON`, no hostapd configuration starts WPS,
  and that the power key has exactly its readers: the driver
  (`mt6361-pwrkey.c`), the daemon (`v5keyd.c`) and the read-only peek.
- It also checks that every channel named in the table exists in the board
  DT and in `v5led`, and that `S35lan` still bridges `eth0` while `S36wan`
  still owns `eth1` - a function claim with no code behind it fails the gate.
- Function cells are ordinary edits: when behaviour changes, this page and
  the code change in the same pull request. A function that quietly changes
  without its row moving is the defect this page exists to end.
- A case that changes (a new revision, a different lamp order) is an ADR, a
  revision of this page and a new test pin, in one change.

## 6. Provenance

The names, the positions and the five-lamp order are the operator's reading
of the case, stated 2026-11-27; the functions are read out of the tree at the
same commit and each row names its file. Where a position is not printed on
the case (the bottom edge's left-to-right order) it is recorded as open
rather than guessed.
