# Guest isolation drill (N05): the visitor reaches the internet and not this box

> Row 29's remaining half. The box side of the guest plane - the bridge, the
> second BSS, the two pools, the zone - is measured at every boot
> ([ADR-0022](../adr/0022-guest-plane.md)); what a boot cannot measure is a
> station. This is the drill that does, and it is written down because it needs
> a phone in someone's hand, which makes it the one step a session cannot do
> for itself.

## 1. Preconditions

- The box runs an image that carries the guest plane (`alpha.28` or later), and
  `ls /sys/class/net/br-guest/brif` names exactly `ap-guest`.
- A station - a phone or a tablet. Nothing on the workstation can play the
  part: its only internet route is the venue WLAN, and moving it onto the guest
  SSID would cut the session that is running the drill.
- The lab key for SSH ([access](../access.md) section 2).

## 2. Read the passphrase, never print it

The guest secret is generated at first boot and lives on `/data`:

    ssh -i _local/keys/v5-agent-ed25519 root@192.168.9.1 \
        cat /data/v5/secrets/wifi_guest_psk

It is not in git, not in this document and not in a release note. Paste it into
the station and nowhere else.

## 3. Arm the counter before the station joins

The management wall is the `input` chain's `drop` policy: `br-guest` may have
DHCP, DNS and ICMP and nothing else, so a guest's `http://192.168.9.1` is
dropped there rather than in `forward`. Count it, so the drill has a number and
not an impression:

    ssh -i _local/keys/v5-agent-ed25519 root@192.168.9.1 \
        'nft insert rule inet v5 input iifname "br-guest" ip daddr 192.168.9.1 counter comment "n05 drill"'
    ssh -i _local/keys/v5-agent-ed25519 root@192.168.9.1 \
        'nft -a list chain inet v5 input' | grep 'n05 drill'

Write the handle down. The rule is an instrument, not a configuration: it is
not in `configs/net/nft.json`, and a reboot or a writer re-apply clears it.

## 4. Join, and read the box side first

Join `V5-WiFi-Guest` on the station. Then, on the box:

    grep -h 'ap-guest: STA' /data/v5/logs/messages.log | tail -3   # associated, key negotiation, CONNECTED
    cat /data/v5/dnsmasq.leases                                    # a 192.168.10.x lease
    ping -c 2 <that address>                                       # the guest answers the box

A lease and an association are what make the next step meaningful: without
them a timeout proves nothing, because there was no one to time out.

## 5. The two attempts

On the station:

1. **Open any website.** It must load - that is `guest -> wwan0` through the
   zone's `forward_to`.
2. **Open `http://192.168.9.1`.** It must **not** load. A timeout or a
   connection error is the pass; a login page, a 401 or a 404 is a failure,
   because all three mean something answered.
3. **With a second guest station (ADR-0022, amended 2026-11-26): reach it.**
   From the first station, ping the second, or open any peer-to-peer app
   between them. It must **work**: the isolation is the guest network against
   the main network, and guests are not isolated from each other. A failure
   here means an `ap_isolate` came back into the guest profile, or the bridge
   is handing frames to the firewall again - read
   `net.bridge.bridge-nf-call-iptables`, which the model keeps at 0.

## 6. Read the counter, then clean up

    ssh -i _local/keys/v5-agent-ed25519 root@192.168.9.1 \
        'nft -a list chain inet v5 input' | grep 'n05 drill'
    ssh -i _local/keys/v5-agent-ed25519 root@192.168.9.1 \
        'nft delete rule inet v5 input handle <handle>'

The packets counter is the box-side half of the failure: the attempt arrived
and was dropped here, rather than having never left the station. A browser
retries, so expect several packets per attempt.

## 7. What a failure looks like

| seen | meaning |
|---|---|
| the page loads | an `accept` for `br-guest` tcp 80 exists somewhere ahead of the drop; `nft list chain inet v5 input` will name it |
| the counter stays 0 and the page times out | the attempt never reached the box: check the association line and the lease before blaming the ruleset |
| no lease | the pool is not serving: `dnsmasq` should bind `192.168.10.1:67`, and the `guest` tag is set by `interface=br-guest` |
| the station joins and the internet fails | the zone forwards to `wan` only; check `nft list chain inet v5 forward` for `br-guest -> wwan0 accept` and the masquerade rule |

## 8. Record

The drill's record goes to `_local/evidence/<date>-guest-n05/`: the station's
association line, the lease, the two attempt outcomes and the counter reading.
With a second station, the guest-to-guest outcome is recorded with them; the
2026-11-17 run predates that check, so it is **not yet recorded**.
Checklist row 29 then moves from `partial` to `done` with those numbers in its
note - a claim about a visitor needs the visitor.
