# The vendor iw is replaced by v5wifid, and what the device taught it

> **Answer:** the image's last vendor userspace component is gone from the boot
> path. `v5wifid` (C, nl80211 over generic netlink, 112 KB static aarch64) does
> the three things `S35lan` used `iw` for - create an AP netdev on `phy0`,
> create one with a chosen address, delete a netdev - with the same argument
> shapes. It is proved on the device on 2026-11-16 (add, add-with-address,
> delete, and a live replacement of the running AP). One boot has not yet run
> the whole path *from the image*, so the registry keeps the pair at
> `instrument`.

## What actually used iw

`iw` was not a debugging convenience. `/etc/rc.d/S35lan`, the boot script that
brings up the LAN, needed it three times
([S35lan](../../rootfs/etc/rc.d/S35lan)):

    $IW phy phy0 interface add ap-mld0 type __ap addr "$base"   # MLO path
    $IW phy phy0 interface add "$AP"    type __ap               # dual-BSS path
    $IW phy phy0 interface add "$AP5"   type __ap               # dual-BSS 5 GHz
    $IW dev <name> del                                          # reap a stale netdev first

hostapd cannot create its own interface here: the OpenWrt ap-mld build binds an
existing netdev, and the dual-BSS fallback needs a second one with a different
address. That is why the call sites exist at all.

The vendor binary was 141,608 B of `iw` 1.0 plus 67,992 B of `libnl-tiny`,
staged by [wifi_overlay.py](../../tools/build/wifi_overlay.py) on a recorded
exception. It was the largest single line in
[the hardware audit](../archive/reference/hardware-driver-gaps.md) section 4: a GPL
binary inside a source-first image, not covered by any gate, because `v5check`
reads this repository and never an image.

## The replacement

`src/v5wifi/v5wifid.c` + `src/v5wifi/wifi_nl.c`, built by
[build_net.sh](../../tools/build/build_net.sh) into the same bin directory the
rest of `/usr/sbin` comes from (`v5netd`, `v5nft`, `v5dhcp`, `v5wan`).
No libnl, no libmnl: the netlink messages are built by hand and the encoders are
pure functions, so a host test can check the wire format without a kernel.

The CLI keeps iw's spelling on purpose - `phy <phy> interface add <name> type
__ap [addr <MAC>]` and `dev <name> del` - so the call sites in `S35lan` are a
variable swap and a reviewer can diff them one for one. `S35lan` calls
`/usr/sbin/v5wifid` and nothing else; the vendor fallback existed for one day
(alpha.24 removed `iw` from the image and the fallback with it — a missing tool
is logged, because a vendor binary covering for it would make the AP work for
the wrong reason).

## What the device taught (and the host test could not)

Two bugs, both found only on hardware:

1. **The family reply is bigger than a request buffer.** `CTRL_CMD_GETFAMILY`
   for nl80211 answers with the family's whole op list: 2,556 bytes measured.
   With a 1,024-byte reply buffer the copy was truncated, the attribute walk
   never ran, and the tool reported "no family id in the reply". Fixed by a
   8,192-byte reply buffer plus a hard rule: a reply larger than the buffer is
   an `-EMSGSIZE` error, never a silent truncation.
2. **`NL80211_CMD_DEL_INTERFACE` is 8, not 9.** 9 is `NL80211_CMD_GET_KEY`, so
   the "delete" sent a key query with an ifindex, the kernel answered
   `ENETDOWN` and nothing was deleted - which reads exactly like a driver
   refusing to remove a down interface. The host test asserted 9 as well,
   because it was written from the same wrong constant; the device was the
   first thing that disagreed. That is the substitution protocol's point in one
   incident: a static contract that agrees with your own mistake proves
   nothing.

A third, smaller one: a netlink socket can hold a previous request's trailing
`NLMSG_DONE`, so the next `recv()` returns the wrong datagram. `v5wifid`
drains the socket before every send.

## The measurement (2026-11-16, slot A, alpha.23)

    add   v5wifid phy phy0 interface add v5p_e type __ap        -> created
    del   v5wifid dev v5p_e del                                 -> gone
    add   v5wifid ... add v5p_f type __ap addr <locally-administered MAC>
    del   v5wifid dev v5p_f del                                 -> gone

Cross-checked against the vendor tool on the same kernel, same state: a netdev
created by `v5wifid` is deleted by `iw`, and one created by `iw` is deleted by
`v5wifid`. Then the live AP itself was rebuilt with the new tool: hostapd
stopped, `ap-mld0` deleted and re-created by `v5wifid` with its existing
address, `ip link set up`, hostapd.mlo restarted, `AP-ENABLED` on link 0 and
the 5 GHz link scanning its 160 MHz channel. The bridge kept `eth0`, so the
management path (wired) was never at risk; the phone association is the
operator's acceptance.

Host test: 59 checks over the message layout, the family reply parser, the ack
parser and the argument parsers - `tests/unit/c/run_v5wifid_tests.sh`, driven
by `tests/unit/test_v5wifid_c.py` (WSL on this workstation).

## What is not replaced, and what would promote it

- `src/v5wifi/wifi-probe.sh` still uses `iw` for `reg set` / `reg get` /
  `dev`. It is a host-side probe script, not a boot path, and the regulatory
  domain is already solved in the image by the signed `regulatory.db`
  ([wifi-capability-matrix](../archive/reference/wifi-capability-matrix.md)). If that
  script is ever needed on a device, those two commands are what `v5wifid`
  would have to learn next.
- Promotion to `replaced` in
  [the registry](../reference/vendor-components.md) needs the fourth criterion
  of [the substitution protocol](../archive/reference/substitution-protocol.md): an
  image that does not carry `iw` at all, booting and holding. The next image
  does exactly that - `wifi_overlay.py` stages no vendor userspace any more -
  so the promotion is one boot plus one phone association away, and it belongs
  in the release note of that image, not in a later audit.

Evidence: (local workstation capture).
