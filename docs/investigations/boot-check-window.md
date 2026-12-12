# The boot check said FAILED on a boot that worked

> **Symptom.** Every cold boot of `5.0.0-alpha.22` wrote
> `00:00:36 internet FAILED (tried 10.x.y.z 10.x.y.w)` into
> `/data/v5/logs/modem-up.log` and then carried traffic a minute later. Six
> consecutive boots are in that log, six different bearers, the same line. A
> record that says a working boot failed is worse than no record: it sent a
> whole evening's investigation after a modem that was healthy
> ((local workstation capture)).

## What was wrong

The check was **one shot**: three pings to `8.8.8.8` through the bearer
gateway and then the alternate address from tag `0x8121`, run immediately
after the dial. The bearer does not forward at that moment - it starts about
ninety seconds after power-on - so the probe measured the network's warm-up and
reported it as a fault.

## The window

Section 6 of [`v5modem-up.sh`](../../src/lg6151m-modem/lg6151m-modem-up.sh) is a window
now: each round tries both gateways, the round is announced with the countdown
that is left, and the window ends with one conclusion line that names the
gateway and the seconds it took. `V5_MODEM_WAIT` is the window in seconds
(default 120, `0` is a single round).

Two things the first hardware boot of that change taught (alpha.23.dev.1,
2026-11-16):

* **The wrapper cut the answer off.** [`S30modem`](../../rootfs/etc/rc.d/S30modem)
  ran the script under a flat `timeout 120`, which is shorter than the window
  it wraps: the window printed four rounds and was killed before it named its
  conclusion. The budget is derived now (`V5_MODEM_WAIT` + 60 s) and a budget
  kill is logged apart from a failure.
* **The window was gating the boot chain.** rcS waited for the whole window, so
  br-lan, the AP and SSH came up two minutes after power-on where they used to
  come up in forty seconds. The route goes in before the first probe and the
  proving runs detached now, so the boot chain is as fast as it was and the
  rounds and the conclusion still reach the log. `V5_MODEM_BLOCK=1` keeps the
  synchronous path for the bench and for `BootCheckWindowTest`, which is what
  the exit code describes.

Measured on `alpha.23.dev.2` (p26, sha256 `86cb99de…`): SSH reachable 36 s
after power-on, `00:00:23 internet ok via 10.7.41.129 after 3s`, `== done`,
`default via 10.7.41.129 dev wwan0 onlink`, `ping 8.8.8.8` 0 % loss. The
multi-round path is measured on the dev.1 boot (four rounds, countdown from
102 s to 33 s) and in `BootCheckWindowTest`.

## What this does not fix

The bearer still takes about ninety seconds to forward on some boots; the
window reports that honestly instead of calling it a failure. Making the wait
short *and* true is the dial's own problem - it has no watchdog and no re-dial
(`CHANGELOG.md`, "Still open").
