# The LAN stack moves into the image: br-lan, AP, DHCP and NAT from the boot chain

## Conclusion

The device is now a working 5G router from a plain cold boot with no `/data`
staging: `S35lan` builds `br-lan` over both GMAC ports, puts
`192.168.9.1/24` on the bridge, loads the source-built `mt7996e` from the
image, starts `hostapd` 2.12 (SSID `V5-WiFi-2G`, WPA2, 802.11ax, ch6),
runs BusyBox `udhcpd` with the operator DNS, and installs the nftables
ruleset that masquerades the LAN onto `wwan0`.

The wired path was accepted from the PC itself: real TCP and DNS flows from
`192.168.9.250` crossed `br-lan`, the forward chain and the masquerade rule,
and returned answers from the internet (see *Verification*). The AP is on air
with `wlan0` bridged into `br-lan`; client association and the mobile test
are the operator's next step.

## Why the base image could not do this

The alpha.8 base rootfs was assembled during P4/P5 and carried three defects
that only show up when the stack is asked to run from the boot chain:

1. **The shipped `mt7996e.ko` does not register on this board.** It is the
   plain tree build; probe fails in `mt7996_register_device` with `-EINVAL`
   (measured 2026-11-11, `dmesg`). The E13-patched module built from
   `/root/v5-e13b-kernel` is the only build that produces a wiphy here.
2. **The firmware names do not match.** The base ships
   `lib/firmware/mediatek/mt7996/mt7996_wm.bin` and friends, while the MT7992
   asks for `mt7992_*_23.bin`. A missing name costs a 60 s
   `request_firmware` userspace fallback and then `-EINVAL`.
3. **Nothing served the LAN.** There was no `hostapd`, no `nft`, no signed
   `regulatory.db`, and the only LAN logic lived in the `/data` staging tree
   (`v5lan-up.sh`, run by hand), which is exactly the quarantine ADR-0010 is
   meant to end.

There was also a boot-order conflict: `rcS` claimed `192.168.9.1/24` on the
carrier port before the service scripts ran, so a bridge built later would have
had a competing connected route on the same subnet (the alpha.10 defect).

## What ships now

`tools/build/wifi_overlay.py` assembles an overlay tree from pinned, source-
built or official inputs, and `rootfs_release.py --overlay-root` copies it
into the image and records every hash in the release manifest:

| Path in the image | Source | Identity |
|---|---|---|
| `/usr/sbin/hostapd` | hostapd 2.12, static-pie, OpenSSL 3.0.16, SAE, 11ax/be | `357ded9b…` |
| `/usr/sbin/nft` | nftables 1.1.7 static, mini-gmp | `a513b440…` |
| `…/mt7996/mt7996e.ko` | E13-patched build for 6.18.44-v5 | `066541cf…` |
| `/lib/firmware/mediatek/mt7996/mt7992_*.bin` | official linux-firmware | [p4-firmware-inventory](../../packages/p4-firmware-inventory.tsv) |
| `/lib/firmware/regulatory.db(.p7s)` | wireless-regdb 2026.09.03, signed | `7e236cae…` / `50332f0d…` |

`rootfs/etc/rc.d/S35lan` owns the runtime side. It runs after `S30modem` (its
NAT zone names `wwan0`) and before `S40ssh` (SSH binds the address it
creates), waits at most 20 s for `wlan0` and wraps hostapd in a 40 s timeout,
and logs a verdict line. `rcS` skips its address fallback when the script is
present, so only one writer claims the LAN.

DHCP is BusyBox `udhcpd` (dnsmasq is still not packaged): the pool is rendered
per boot because the operator DNS changes with every dial, and `$!` from
`udhcpd -f` is the process identity - the BusyBox pidfile path is a
compile-time constant under `/var`, which this image does not have.

NAT is one `v5nft apply` transaction rendered from
[configs/net/nft.json](../../configs/net/nft.json): default-drop input, a
lan zone that allows DHCP/SSH/HTTP/ICMP and forwards to the wan zone, and
`oifname "wwan0" masquerade`. The demo port-forward and the port-9000 reject
from the P3 skeleton were removed: a shipped model must not open the PC's port
80 to the carrier.

## Verification (cold boot, 2026-11-11)

Boot log, in order:

```
rcS: start S35lan
lan: created br-lan
lan: bridge mac <bridge-mac>
lan: bridged eth0
lan: bridged eth1
lan: 192.168.9.1/24 on br-lan
lan: ip_forward=1
wifi: loaded mt7996e
wifi: wlan0 present after 0s
wifi: hostapd-2g up (pid 1539)
wifi: ap up on wlan0
lan: dhcp on br-lan, dns 198.51.100.1 (pid 1550)
lan: nft applied (lan -> wwan0 masquerade)
lan: done eth0:carrier=1 eth1:carrier=0 br=br-lan ap=up
```

State: `br-lan` up with `eth0`, `eth1` and `wlan0` as ports,
`192.168.9.1/24` on the bridge, `wwan0` with the carrier address and the
default route, `ip_forward=1`, `wlan0` operstate `up`/carrier `1`.

DHCP was exercised with a client on a temporary bridge port: lease
`192.168.9.123`, router `192.168.9.1`, DNS `198.51.100.1`, 43200 s - the
pool, the lease file and the operator-DNS pass-through all work.

### The PC-side acceptance, and the wedge it needed

The PC's wired NIC is statically configured (`192.168.9.250/24` and
`192.168.8.250/24`) **without a default gateway**, and this session has no
administrator token to add one. Plain "PC uses the device as its gateway"
therefore cannot be established from this PC without changing its
configuration, which the operator forbade (WiFi must stay untouched).

What was established instead, with no change to the PC:

- `ping 192.168.9.1` from the PC answers through the bridge (ARP resolves to
  the bridge MAC).
- A temporary DNAT wedge on the device mapped `192.168.8.1:8080` to
  `1.1.1.1:80` and `192.168.8.1:53` to the operator DNS. The PC's own
  `curl http://192.168.8.1:8080/` returned **HTTP 403 from a Cloudflare
  edge** (`remote_ip=192.168.8.1`), and
  `Resolve-DnsName -Server 192.168.8.1` returned an answer. The DNAT counters
  advanced (`packets 1 bytes 52`, `packets 1 bytes 63`) and `wwan0` moved
  frames, so the flows crossed `br-lan` -> forward -> masquerade -> `wwan0`
  and back. DNAT is exactly the nat machinery under test: without the
  masquerade the private source would never have produced an answer.

The wedge was removed after the test. A client that is configured the normal
way (DHCP, or a static default route) uses the plain forward path.

### Operator acceptance (2026-11-11)

The wedge was a substitute for the client configuration this session cannot
change; the operator's tests are the real acceptance, and both passed:

- **Mobile:** a phone associated with `V5-WiFi-2G` (WPA2, ch6, 802.11ax),
  received a lease from `udhcpd` and used the connection through the 5G
  uplink.
- **Wired:** the operator switched the PC's wired NIC from the static pair to
  DHCP; it took a lease from the same pool and reached the internet through
  the device, with no device-side change.

Both clients therefore crossed `br-lan` -> forward -> masquerade -> `wwan0`
on the plain path. This is what alpha.13 ships.

## Open

1. **MAC stability.** The GMACs get random MACs every boot (no NVMEM/DT
   source), so `br-lan` changes identity too and peers must re-ARP after a
   reboot. Measured on 2026-11-11; not addressed.
2. **5 GHz AP.** The regdb blocker is gone, but `mt7996e` registers one wiphy
   for both bands, so a 5 GHz BSS cannot run while the 2.4 GHz BSS owns the
   radio. The profile exists in [configs/wifi](../../configs/wifi).
3. **Association passed, throughput and soak are open.** The operator's phone
   associated and used the uplink; throughput, 20 clients and a 24 h soak have
   not been measured.
4. **Declarative renderers are still unwired.** `v5netd`, `v5dhcp` and
   `v5wan` exist and are tested on the host; the device path is the shell
   script plus `v5nft`. That is deliberate for this round - one writer, no
   half-configured bridge - and is the P3 follow-up.
5. **dnsmasq is still not packaged**, so DNS is the operator's, passed through
   DHCP; a local resolver, guest BSS isolation and the AN8855 switch ports
   remain open.

## Evidence

- Boot and state captures: (local workstation capture) (this round),
  and (local workstation capture).
- Image: the shipped `_local/build/p1/rootfs-v5.0.0-alpha.13.squashfs`
  (SHA-256 in [VERSIONS.tsv](../../VERSIONS.tsv)), flashed to `p26` and read
  back byte-identical. During bring-up the same stack ran from the
  `5.0.0-alpha.13-dev` image
  (`8148afdf2cd20e98fccee48b8593c7d03d7e71bfdff7b78d6192513f2888b6bb`).
