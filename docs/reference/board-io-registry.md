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
| 1 | `LED-WAN` | front panel, lamp 1 of 5 (top) | Wired-uplink lamp. Driven by OpenWrt `netdev` trigger on `eth1` or `lg6151m-led`. | `gpio-leds` node `green:wan` (pio 16), `openwrt/feed/lg6151m-base-files/files/etc/uci-defaults/10-lg6151m-defaults`, `src/lg6151m-led/lg6151m-led.c` |
| 2 | `LED-5G` | front panel, lamp 2 of 5 | Cellular data-plane and quality lamp, tri-colour (**green** / **amber** / **red**). | `green:5g` pio 199, `amber:5g` pio 197, `red:5g` pio 198 — `board/lg6151m/mt6990-fiberhome-lg6151m.dts`, `src/lg6151m-led/lg6151m-led.c`, `openwrt/feed/lg6151m-hw/files/lg6151m-led` |
| 3 | `LED-4G` | front panel, lamp 3 of 5 | Cellular 4G signal lamp, tri-colour (**green** / **amber** / **red**). | `green:4g` pio 194, `amber:4g` pio 195, `red:4g` pio 196 — `board/lg6151m/mt6990-fiberhome-lg6151m.dts`, `src/lg6151m-led/lg6151m-led.c` |
| 4 | `LED-WIFI` | front panel, lamp 4 of 5 | AP status lamp, driven by OpenWrt `netdev` trigger / `lg6151m-led`. | `green:wifi` (pio 191) — `openwrt/feed/lg6151m-base-files/files/etc/uci-defaults/10-lg6151m-defaults`, `src/lg6151m-led/lg6151m-led.c` |
| 5 | `LED-PWR` | front panel, lamp 5 of 5 (bottom of the column) | Power-presence lamp with no V6/platform function and no identified channel (unused EVB GPIO LED channels pio 4/18/19 and PMIC ISINK channels were ruled out on hardware; behaves as a power-rail indicator). | no channel by design of this register: absence checked against `board/lg6151m/mt6990-fiberhome-lg6151m.dts` and `src/lg6151m-led/lg6151m-led.c` |
<!-- /BOARD-IO:FRONT -->

### 2.2 Bottom edge, front to back: three items

Facing the front panel, the three bottom-edge items are arranged front to back
in a single longitudinal line: `SIM` (front), `USB-C` (middle), `RESET` (rear).

<!-- BOARD-IO:BOTTOM -->
| # | Name | Physical position | Function | Control / what proves it |
|---:|---|---|---|---|
| 6 | `SIM` | bottom edge, front (1 of 3) | The modem's SIM slot. The card is the cellular identity: `lg6151m-modemd` asks `AT+CPIN?` every keep pass and publishes `modem.sim` (`ready`/`absent`/`locked`/`unknown`). A card that is out or locked reds both signal lamps at once, ahead of any stale bearer (a pulled card leaves `wwan0`'s old address in place). The supervised redial (`lg6151m-modem-up`, at most 6 an hour) rebuilds the bearer when the modem allows it; re-inserting a card at runtime is not a tested gesture. | `AT+CPIN?` on the AT channel, `modem.sim` on the bus - `src/lg6151m-modemd/lg6151m-modemd.c`, `src/lg6151m-modemd/modemd_query.h`, `src/lg6151m-led/lg6151m-led_core.c` |
| 7 | `USB-C` | bottom edge, middle (2 of 3) | Device-mode LAN + OOB link over a physically **16-pin USB 2.0-only** Type-C receptacle (8 contacts per side; SuperSpeed TX/RX pins unpopulated, max High-Speed 480 Mbps). Early in boot `lg6151m_usb` binds one gadget (`ncm ecm` by default) and `usb0` carries `169.254.9.1/16` protected by firewall zone (`usb`) (ICMP and key-only SSH). Once `br-lan` is ready, `lg6151m-usb-apply` can bridge `usb0` onto `br-lan`. | `lg6151m_usb` (`LG_USB_FUNCS`), `lg6151m-usb-setup`, firewall zone `usb` - `openwrt/feed/lg6151m-base-files/files/usr/sbin/lg6151m-usb-setup`, `openwrt/feed/lg6151m-base-files/files/etc/uci-defaults/10-lg6151m-defaults`, `docs/architecture.md` |
| 8 | `RESET` | bottom edge, rear (3 of 3), recessed hole (needs a pin) | Hardware reset key managed by `lg6151m-keyd` / procd (`KEY_RESTART`, physically verified on pio 110). | pio 110, `KEY_RESTART` - `src/lg6151m-keyd/lg6151m-keyd.c`, `src/lg6151m-keyd/key_core.h`, `openwrt/feed/lg6151m-hw/files/lg6151m_keyd.init`, `docs/architecture.md` |
<!-- /BOARD-IO:BOTTOM -->

### 2.3 Back panel, top to bottom: five items

<!-- BOARD-IO:BACK -->
| # | Name | Physical position | Function | Control / what proves it |
|---:|---|---|---|---|
| 9 | `POWER` | back panel, item 1 of 5 (top) | **Held 4 s it shuts the box down cleanly** (`--power-hold-ms`, 4000 -> `/bin/poweroff`); PMIC hard cut past about 8 s (ADR-0044). | `src/lg6151m-pmic/mt6361-pwrkey.c` (bit 4 of MT6361 `0x0c0`, 0 = pressed) -> `KEY_POWER` -> `src/lg6151m-keyd/lg6151m-keyd.c` (`--power-hold-ms`, 4000) -> `/bin/poweroff`; `openwrt/feed/lg6151m-hw/files/lg6151m_keyd.init` |
| 10 | `WPS` | back panel, item 2 of 5 | **Physical slot switch (`ADR-0050`).** pio 1 `KEY_WPS_BUTTON` handled by `lg6151m-keyd` (`--boot-check`) using `lg6151m-slot switch <peer> --yes`. | pio 1, `KEY_WPS_BUTTON` - `src/lg6151m-keyd/lg6151m-keyd.c`, `openwrt/feed/lg6151m-slot/files/usr/sbin/lg6151m-slot`, `docs/architecture.md` |
| 11 | `LAN1/WAN` | back panel, item 3 of 5, 2.5G jack | The uplink jack (`eth1`, RTL8221B, 2.5G) assigned to `wan` in OpenWrt board defaults. | `eth1` - `openwrt/feed/lg6151m-base-files/files/etc/board.d/03_lg6151m_network`, `docs/reference/board-io-registry.md` |
| 12 | `LAN2` | back panel, item 4 of 5, 1G jack | The LAN jack (`eth0`, RTL8211F, 1G) assigned to `lan` in OpenWrt board defaults. | `eth0` - `openwrt/feed/lg6151m-base-files/files/etc/board.d/03_lg6151m_network`, `docs/reference/board-io-registry.md` |
| 13 | `DC` | back panel, item 5 of 5 (bottom) | The DC power input (original adapter: 5.5×2.1 mm barrel, 12 V 2.5 A). No software reads or controls it; the `USB-C` jack is not a power input. | no software path; the case and original adapter rating are the evidence |
<!-- /BOARD-IO:BACK -->

## 3. What this register refuses to claim

An open field is recorded as open, not filled with the likeliest answer:

| Field | State | Evidence / what would close it |
|---|---|---|
| `LED-PWR`'s exact circuit | no DT node, no driver; stock EVB GPIO channels (`pio 4 / 18 / 19`) and PMIC ISINK channels were ruled out on live hardware | behaves as a hard-wired power-rail indicator; exact rail only verifiable via schematic or PCB trace |
| `POWER`'s hardware path | closed: MT6361 `PWRKEY` (`0x0c0` bit 4) read via `mt6361-core` MFD / `mt6361-pwrkey` | verified by physical short press |
| which pad the `RESET` hole is on | closed: `pio 110` (`RESET_KEY`); stock EVB `pio 6` (`RESTORE_KEY`) stayed silent and was removed from DTS | verified by physical press (`mt-eint 110`) |
| bottom-edge layout | closed: longitudinal front-to-back order `SIM` → `USB-C` → `RESET` (facing front panel) | verified by physical inspection of the case |
| `USB-C` physical lanes | closed: 16-pin USB 2.0-only receptacle (8 contacts per side, SuperSpeed pins unpopulated) | verified by physical inspection of the receptacle and High-Speed gadget link |
| `DC` jack voltage and current | closed: 5.5×2.1 mm barrel, 12 V 2.5 A | read from the supplied original adapter |
| `5g_evb_sim` / `5g_evb_wifi_mesh` / `5g_evb_net_mode` (`pio 18 / 19 / 4`) | closed: unwired to any case lamp; removed from board DTS | verified by live GPIO toggle/blink test with zero lamp change |

## 4. What this corrected (2026-11-27)

Position claims that were wrong, and the pages that carried them:

| Was | Is | Where it was fixed |
|---|---|---|
| the WAN lamp was "the top panel's wired-egress lamp" | it is the front panel's top lamp (`LED-WAN`) | board-facts 4, health-plane 7, hw-surface-bringup 2, `src/lg6151m-led/lg6151m-led.c`, `src/lg6151m-led/lg6151m-led_core.h` |
| the two device-tree keys were "front-panel keys" | `RESET` is on the bottom edge, `WPS` on the back panel | board-facts 4.1, [config-matrix](config-matrix.md) |
| "four LAN ports" were ordered by "the front panel" | this board has no switch, and its LAN jacks are on the back panel | dsa-an8855 E3, Risks, Open questions |
| the front panel was "eleven GPIO LEDs" | it is **five lamps**; eleven channels exist in the DT, eight of which drive four of the lamps | `src/lg6151m-led/lg6151m-led_core.h`, hw-surface-bringup 1 |
| `LED-WIFI` blinked "at 1 Hz" | it did, at one toggle per 2 s pass (a 4 s period), while `health.overall` was `down` - until 2026-12-01, when the lamp stopped being the panel's beacon and the blink with it | health-plane 7, hw-surface-bringup 2, `src/lg6151m-led/lg6151m-led_core.h` |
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

The names, the positions, the five-lamp order, the bottom-edge front-to-back
order, the 16-pin USB-C receptacle geometry, the 12 V 2.5 A (5.5×2.1 mm)
adapter rating, and the button/LED GPIO probes are physically verified on the
LG6151M unit; the software functions are checked against the repository tree by
`tests/unit/test_board_io_registry.py`.
