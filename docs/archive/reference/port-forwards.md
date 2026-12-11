# Port forwards and DMZ: where an operator's forward lives, and how it reloads
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/port-forwards.md`; see [what `docs/archive/` means](../README.md).

> **Status: implemented 2026-11-19.** `v5nft` merges the operator's overlay
> (`v5.portmap.v1`) into the rendered ruleset, the GUI edits that overlay and
> applies it in one call; the device proof lives in the untracked
> (local workstation capture) (its README names every file).
> What is **not** proved here is reachability from the internet: no public
> address exists in this venue (see the last section).

## The question this page answers

A port forward is **runtime data**, not image data: an operator adds one, changes
the host, or removes it, and none of that is a rebuild. `configs/net/nft.json`
is the baseline and it is baked into the image, so the question is ownership:
who may add a forward, and what may it name.

## Decisions

1. **The tracked model stays the baseline.** `nft.json` keeps
   `"port_forwards": []` and defines the zones, the policies and the NAT; a
   shipped image must never open an operator's host to the carrier.
2. **Operator forwards live in `/data/v5/etc/portmap.json`** (root-owned 0600,
   schema `v5.portmap.v1`), and **every** `v5nft` invocation merges it:
   the path is `--portmap` with that default, so `S35lan`'s boot apply and
   `v5fw`'s reconcile see the same rows without being told. A reconcile that
   could not see the overlay would delete the operator's forwards every
   interval - the failure this default exists to prevent.
3. **`v5nft` validates, never trusts.** An entry must be `tcp|udp`,
   `listen_port` 1..65535, `to_host` an IPv4 address inside a subnet that
   `net.json` declares for a zone of role `lan`, and a `to_port` in range
   (default: `listen_port`). Refused, each in the validator's own words:
   a host outside the LAN (including every guest and usb subnet), a gateway the
   box itself holds, a port the image serves (22 ssh, 53 dns, 67/68 dhcp,
   80 push, 443 gui, 547 dhcpv6), a duplicate `proto`+`listen_port`, a
   malformed `proto`/`name`/schema, and a disabled row that still names an
   unknown host.
4. **Reload is one transaction, not a reboot.** `v5nft apply` renders, then
   installs the table with `nft -f` (delete+create, atomic). A bad overlay
   leaves the previous table in place because render happens first and a
   validation failure never reaches `nft`.
5. **A forward needs its own accept.** After `dnat`, the first inbound packet
   enters the `forward` chain with destination = LAN host, where the shipped
   default-drop policy would drop it (only `established,related` is accepted).
   So every zone that carries an enabled row also emits
   `iifname <wan iface> ct status dnat accept` at the head of `forward`.
   Without it a forward silently does nothing, which is the failure shape this
   page exists to prevent.
6. **DMZ is one entry, not a mode.** `"dmz": {"to_host": ...}` renders a
   catch-all `dnat <family> to <host>` after every named row, plus the same
   accept, and is refused when any row names the same host. Enabling a DMZ is a
   security decision an operator makes; the image ships none, and **the GUI
   does not offer it** - it is an SSH action.
7. **The GUI is an editor, not a second validator.** `POST /api/v1/forwards`
   stages the document 0600, runs `v5nft check --portmap <staged>`, installs it
   with `rename`, then runs `v5nft apply` - so "saved" and "in force" are one
   answer. A refusal changes nothing; a failed **apply** keeps the file (it is
   the operator's intent, `v5fw` retries it) and says so.

## What the device proof shows

Measured 2026-11-19 on `5.0.0-alpha.33.dev.1` with the lab model described in
the evidence directory:

- the rules are present and auditable: `nft list table inet v5` carries the
  `dnat` rows and the `ct status dnat accept` line, and the overlay's rows
  survive a `v5fw` reconcile (it merges the same file);
- a **real forwarded TCP flow** crosses the box: a client on the LAN fetched a
  page from the lab model's forward and the destination host logged the request
  from the box, with the reply un-NATed back to the client. The lab row listens
  on the LAN zone (`iifname br-lan`) and masquerades so one host can play both
  ends - and that same-port path needs bridge hairpin, which the shipping shape
  (`eth1`/`wwan0` in, `br-lan` out) does not;
- per-rule counters are **not** rendered: `nft` reports counters only for rules
  that ask for them, and a `counter` statement would make the model disagree
  with every listing (the diff would never converge). So the flow is the proof,
  not a byte count;
- a document the validator refuses changes nothing: `v5nft check` exits 2 with
  the reason, and the installed overlay keeps its previous bytes.

## What it cannot show

- **"Reachable from the internet".** The uplink is a venue DHCP address behind
  the venue's NAT (and it moved during this round: `198.51.100.207/27` one day,
  `203.0.113.28/25` the next), so there is no stable inbound path to test from
  the outside, and a rule installed anyway would be a claim with no proof.
  Row 25 stays `todo` for that reason and for that reason only: the model, the
  validator, the renderer, the GUI and the apply path are done and measured.

## Not decided here

- NAT66 and a DMZ behind a second address family; that belongs with row 26.
- Per-rule traffic counters as a UI feature (the kernel keeps them; the page
  does not read them yet).
