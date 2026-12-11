# An uplink is a link: the document, the controls and the page (design)

> **Status: design accepted 2026-12-04, implemented 2026-12-05.** The
> decisions are [ADR-0054](../adr/0054-uplink-plugin-is-a-script-on-a-link.md)
> and [ADR-0055](../adr/0055-address-controls-are-a-trial.md), both accepted;
> this page owns the firmware half: the document, the files rendered from it,
> the control plane, the page, and what a second link changes. The plugin
> itself is [uplink-plugin-design.md](uplink-plugin-design.md). The old
> runtime is recorded as history in [uplink-plugin.md](../archive/reference/uplink-plugin.md) and
> [uplink-socket.md](../archive/reference/uplink-socket.md); `AUTHD_CMD` no longer executes.

**Conclusion:** an uplink a plugin can authenticate is a **link**: one
device, one way to get an address, and one login or none. The link's
document is `uplink.json`; two files the boot chain already reads are
rendered from it; the control plane's `uplink` domain writes it; and the
Uplink page shows it as two choices - *address* and *login* - on one card
per link. This round has one link, `wan`.

## 1. The model

| layer | the question | `wan` today | the choices |
|---|---|---|---|
| link | which wire | `eth1`, the top 2.5G jack | `enable` |
| address | how the link gets one | `uplink.json`, or `wan.env` adopted as its baseline | `dhcp`; `static` with address, prefix, gateway, DNS and MTU; `none` |
| login | who opens the door | `none`, or one installed package run confined | `none`, or one installed plugin |
| path | which exit carries the default route | the egress plan | unchanged |

The path is not part of this design: which exit wins stays where
[ADR-0032](../archive/adr/0032-egress-cellular-and-radio-control.md) put it.

## 2. Two choices, not one list

OpenWrt's page has one list - Static, DHCP, PPPoE and every protocol added
after - because a protocol there does everything. A portal does not: it
needs an address first (measured on the uplink port and recorded in the
historical [uplink-plugin](../archive/reference/uplink-plugin.md), section 5), and it does not
care whether DHCP gave the address or somebody typed it. So a link has two
choices, and every combination is a real network:

| address | login | the network |
|---|---|---|
| `dhcp` | a plugin | a portal: the common case |
| `static` | a plugin | a venue with fixed addresses and a login |
| `dhcp` or `static` | `none` | an ordinary network |
| `none` | a plugin whose plan carries the address | 802.1X: the login comes first and the address after |

One list would make every portal plugin a DHCP client as well.

## 3. The document

`/data/v5/etc/uplink.json`, root-owned, 0600, schema `v5.uplink.doc.v1`:

```json
{
  "schema": "v5.uplink.doc.v1",
  "links": {
    "wan": {
      "enable": true,
      "address": { "mode": "dhcp" },
      "login": {
        "mode": "plugin",
        "plugin": "portal-example",
        "interval_s": 600,
        "settings": {
          "username": "alice",
          "login_url": "http://198.51.100.1/login",
          "probe_url": "http://198.51.100.1/",
          "session_ttl_s": 600
        }
      }
    }
  }
}
```

| key | what it says |
|---|---|
| `links` | one object per link. `wan` is the only key the image accepts; another is refused as *no such link* |
| `enable` | `false` leaves the port up and unaddressed, and runs no login |
| `address.mode` | `dhcp`, `static` or `none` |
| `address`, with `static` | `address` (a host address), `prefix` (8 to 30), `gateway` (inside the subnet), and optional `dns` (up to three) and `mtu` (576 to 9000) |
| `login.mode` | `none` or `plugin` |
| `login.plugin` | an installed package's id |
| `login.interval_s` | 30 to 3600: the runner's fallback cadence, for a run that is not a session's renewal (absent when there is no login) |
| `login.settings` | exactly the manifest's fields that are not `password`, each checked against its type and bounds by the plugin's own validator, never by the page |

An address is checked by the rules the plan already has - a usable host
address, no overlap with the LAN or the bearer's subnet - and the gateway
must be inside the subnet. With `static` and a plugin whose plan is a
network plan, the plan wins while it is live and the static address is what
a failing plugin falls back to (the historical [uplink-plugin](../archive/reference/uplink-plugin.md),
section 5, unchanged).

`login.mode` is `none` or `plugin`; there is no third mode. The transition
that let an `uplink.conf` name a root program as `"mode": "hook"` ended with
step 8: the old path is deleted, and an `uplink.conf` is left untouched and
unread (section 5).

### The contract of the second generation

The charter froze the socket names; this is their successors, in force since
2026-12-05. [uplink-socket.md](../archive/reference/uplink-socket.md) is the historical record of
the frozen names it replaces:

| name | what it is |
|---|---|
| `/data/v5/etc/uplink.json` | the document (`v5.uplink.doc.v1`); replaces `uplink.conf` |
| `login.plugin` | the plugin's id; replaces `AUTHD_CMD` |
| `v5.uplink.plugin.v1`, `v5.uplink.proto.v1` | the package's schema and the host's protocol; the plan's and the state's schemas are unchanged |
| `uplink.<link>.state` | the fact; replaces `uplink.state` |
| `/run/v5/uplink.d/` | per link: `<link>.plan.json`, `<link>.state`, `<link>.pre`, and `<link>.resolv`, the link's own resolvers, written by the address path (`/run/v5/wan.resolv` today) |
| `GET`, `POST`, `DELETE /api/v1/control/uplink`; `POST /api/v1/control/uplink/confirm` with `{"keep": true}` or `{"keep": false}` | the controls |

`plugins.js`, the browser-side surface of the old contract, has no
successor: the page renders a manifest, not a script. The plugin API's
version goes from v1 to v2 in [COMPATIBILITY.md](../../COMPATIBILITY.md),
whose rule that is.

**What does not change in `v5netd`.** The order of merges stays: the boot
path's address plan (`/run/v5/wan.addr.json`) merges first and the link's
plugin plan after it, so when both name the link's device the plugin's
document is the authority, as today. The probe stays the `wan` link's:
`network.wire_probe` is the first hop of that link's plan, on that link's
device.

## 4. What is rendered from the document

The boot chain keeps reading what it reads today. The document is the truth
and two files are artifacts of it, the way `wifi.json` is rendered to
`wifi.env`:

| file | read by | the keys |
|---|---|---|
| `/data/v5/etc/wan.env` | `S36wan`, sourced | `WAN_ENABLE`, `WAN_MODE`, `WAN_ADDR`, `WAN_GW`, `WAN_DNS`, `WAN_MTU`, `WAN_METRIC`: unchanged, so the boot script's contract does not move |
| `/data/v5/etc/uplink.env` | `S36wan`, sourced | `UPLINK_ENABLE`, `UPLINK_PLUGIN`, `UPLINK_INTERVAL`; replaces `uplink.conf` |

The applier rewrites the keys it owns and leaves every other line of
`wan.env` as it found it - the rule the control plane already keeps for a
document it does not wholly own. With a login configured, `WAN_MODE=none`
still submits an ownership-only address plan before the login: it withdraws
what a previous Static plan put on the port, while netd merges the plugin's
own plan and keeps that plan's address.

The files are rendered **whenever the document changes**: by an apply, by an
undo (section 8), and at boot when an undo ran. A trial overwrites them, so
every way out of a trial overwrites them back. Once a document exists they
are no longer edited by hand: a hand edit lasts until the next render.

## 5. Coming from the old files

An upgrade must neither lose the operator's address nor pretend the old
root program is a package. `uplink.conf` is the N-1 of `uplink.json`, and
this is its migration:

1. **No document and a `wan.env`**: the baseline is **adopted** from it -
   mode, address, gateway, DNS, MTU - and written as the document the first
   time the control plane or the renderer needs one. Until then the boot
   chain reads `wan.env` exactly as it does today.
2. **An `uplink.conf` adds nothing to the adoption.** Its keys are not read:
   `AUTHD_CMD` is not looked at and no program runs, and `UPLINK_INTERVAL`
   does not cross. The login is `none` - a `none` login has no cadence. The
   old file stays on the disk, untouched and unread.
3. **Nothing is deleted by an upgrade.** An operator who wants the login
   back installs the package and selects it.

A trial never starts without a previous document
([ADR-0055](../adr/0055-address-controls-are-a-trial.md), decision 2): on a
box that had none, the baseline is written first, and it changes nothing in
force - it is what the box is already doing, written down.

## 6. When a plugin runs

The events are the plugin design's (its section 8). `v5uplink supervise`
is still one supervised service - `v5uplink.svc`, `required = 0` - with one
loop per link: it keeps the boot run's cadence, renews a session at half
its `ttl_s`, looks once a second for a link that came back or changed its
address, and stays quiet while a link has no login.

## 7. The control plane

The `uplink` domain under [ADR-0030](../archive/adr/0030-control-plane.md) and
[ADR-0034](../archive/adr/0034-deferred-control-jobs.md):

| | `uplink` |
|---|---|
| document | `/data/v5/etc/uplink.json`, and `/data/v5/secrets/uplink/<link>/<plugin>/` |
| the body of a POST | `data` is `{"links": {...}}`: the document without its `schema` line, the same shape for every link the image will have, so a second link is one more key and not a second API. A `password` field travels inside `login.settings` and never comes back: the engine moves it into the secret tree before the document is written, and keeps what was there as `<key>.prev`. A request that carries a password moves the login half, though the document's bytes do not change: the runner is restarted, and reads it at once |
| checker | `v5uplink check`: the document's rules (section 3), and the settings against the plugin's manifest |
| applier | `v5uplink render` (the two files of section 4); the boot script's own address path for the address half, called as `v5wan-apply.sh` already calls it; then `RESTART v5uplink` when the login half changed |
| deadline | 45 s, the `wan` domain's: the address path may wait out a DHCP attempt. The domain had 10 s before this shape shipped |
| verify | the address `v5netd` reports on the link's device is the document's, or the lease's; and after a restart the state file is newer than the apply |
| tentative | when the address half moved - and `DELETE` is a trial too when the image default moves the address ([ADR-0055](../adr/0055-address-controls-are-a-trial.md)) |
| while a trial is open | `POST` and `DELETE` are refused, `409 pending` |

**What verify says**, case by case, because the venue's facts are not the
document's:

| the change | verified when | when it is not |
|---|---|---|
| `address.mode` to `static` | the address is on the link's device | the apply failed: the previous document is back, `502` |
| `address.mode` to `dhcp` | no static address of the document's is left on the device | the lease is **not** judged: with no cable or no server the change is applied and the answer says `lease: false`, as a failed login is not a failed control |
| `login.mode` to `none` | the state file is newer than the apply and says `absent`, and the link's plan, if it had one, is withdrawn | - |
| `login.mode` to a plugin | the state file is newer than the apply | as today |

The GET view adds `plugins`: every installed package with its verdict and,
for a valid one, its `fields`. That is all the browser ever learns of a
plugin - ids, names, versions and a list of typed, labelled fields. While a
trial is open it adds `trial` (section 8).

## 8. The confirm window

The decision is [ADR-0055](../adr/0055-address-controls-are-a-trial.md).

**The files.** `uplink.json` is the document in force.
`uplink.json.prev` is the previous one, from the start of a trial to its
end. `uplink.json.pending` -
`{"schema":"v5.control.pending.v1","domain":"uplink","changed":[...],"secrets_added":[...]}` -
says a trial is open, and lists any secret file that did not exist before
the trial. `uplink.json.pending.undone` is a trial undone at
boot, and `uplink.json.pending.confirmed` one that was kept: their file work
is done, and each waits for the engine to record it. Beside each password
file a trial overwrote there is a `<key>.prev`.

**Opening a trial.**

1. No document? The baseline is written first (section 5). That is not a
   trial: nothing in force changes.
2. Stage, the owner's check, `.prev`, install, the secrets (each with its
   `.prev`), render, the address path, the restart when needed - as
   ADR-0030 runs them, **in a forked job**.
3. Verified: the job writes `.pending`, keeps `.prev`, and answers
   `{"applied":true,"tentative":true,"confirm_by_s":60,"changed":[...]}`.
   The audit row says `tentative`.
4. The serve loop, which did none of that work, learns that a trial is open
   from the record on the disk when the job ends, and starts the window in
   memory.

**Keeping a trial.**

5. The page: `POST /api/v1/control/uplink/confirm` with `{"keep":true}`.
   The loop answers at once.
6. Over SSH: `v5uplink confirm`. It sends `CONFIRM uplink` to the engine's
   socket, `/run/v5/webd.sock` - the line socket that answers `PING` and
   `STATUS` today - and `OK` means the files are done. When the socket does
   not answer, the verb does the same file work itself.
7. **All of it is one operation**: the record is renamed
   `.pending.confirmed`, and `.prev` goes - the document's and every
   secret's. The engine's poll finds the renamed record within its second,
   at start or while it still counts a window, which it then drops, and
   dispatches the job that writes `confirmed` and removes the file. Every
   row of the ledger comes from a job, so the serve loop never writes it
   under a job of another domain.

**Undoing a trial.**

8. The window closes, or the confirm said `{"keep":false}`, or an engine
   finds `.pending` at its start or on its poll. The engine **forks an undo
   job** - a new kind after ADR-0034's `APPLY` and `RESET` - and serves on.
9. The job puts `.prev` back as the document, restores each overwritten
   secret from `<key>.prev` and unlinks any secret listed in
   `secrets_added`, renders, runs the address path (passing
   `--no-boot-undo` to `S36wan`) and the restart, deletes `.pending`,
   and writes `reverted`, `unconfirmed`. **With no `.prev` beside the record
   it deletes nothing** - the previous document is lost, or the boot verb of
   step 10 has already put it back - and renders what is in place, with
   `no_previous` in the row.
10. **At boot**, before `S36wan` reads its two files, it runs one bounded
    verb of the document's owner, `v5uplink undo-pending` - **only on the
    boot path**, never when `S36wan` is invoked at runtime by
    `v5wan-apply.sh` or the `uplink` applier/undo job (both pass
    `--no-boot-undo`, so an egress switch or an undo job cannot prematurely
    trip or double-record a live trial). A `.pending` there at boot means
    the power went out on a trial. The verb does to the files what the undo
    job does - `.prev` back, overwritten secrets back and `secrets_added`
    unlinked, **render**, so that the files `S36wan` is about to read are
    the previous ones - renames the record to `.pending.undone`, and
    returns; with no `.prev` it renders what is there and deletes nothing,
    for the reason of step 9. It is file work only: no network, and a
    deadline of its own, so it cannot hold a boot. `S36wan` then runs its
    address path on the restored files.
11. **At the engine's start** the order is fixed: bind, touch `web.serve`,
    enter the poll - and only from inside the loop dispatch the undo of a
    `.pending` and the recording of a `.undone` or a `.confirmed`. An undo
    that ran before the loop turned would be stopped by the `web.serve` row
    the moment it passed 15 s, and the engine would start and undo again
    for ever.

**Other writes meanwhile.**

12. With a `.pending` on the disk, a `POST` or a `DELETE` on the domain is
    refused, `409 pending`: a second apply would make the unconfirmed
    document the previous one. ADR-0034 already refuses a second live job
    with `409 busy`; this is the same answer for a trial nobody has kept.

**The page's view of a trial.** The GET view carries, while one is open:

```json
"trial": { "changed": ["address"], "confirm_by_s": 42,
           "on_trial": { "mode": "static", "address": "198.51.100.10", "prefix": 24 },
           "previous": { "mode": "dhcp" } }
```

`confirm_by_s` is what is left of the window, from the engine's memory. A
page that reloads, or a second browser, shows the same trial from the same
record. There is no `trial` object when none is open.

The window is 60 seconds. The number is this page's.

## 9. The page

The Uplink page holds the egress plan and the default path, then the links:
this round one card per link, *Wired uplink*:

- **Address**: DHCP, Static, Off. Static shows address, prefix and gateway;
  DNS and MTU sit under a closed *advanced*.
- **Login**: None, then one entry per installed package that declares the
  link. A package that is refused is listed, greyed, with its reason.
  Choosing one renders its fields in the manifest's order. A password shows
  the word *set* and an empty box.
- **Status**, from the state file: the state word, the reason word, the age
  of the last run, the plan's word, and whether a certificate went
  unverified.
- **A note** that a plugin is installed over SSH, with a link to the
  runbook. There is no upload button this round.

**Saving** is one POST for both halves. When the address half moved, the
page shows the trial: a countdown, the address on trial, the one that comes
back, and two buttons - *keep these settings* and *undo now*. The countdown
is driven by the shell's one-second poll, in the page's `update()`; a page
starts no timer (`webcheck` refuses one). A page that reloads inside a trial
finds `trial` in the GET view and shows it again.

**What it says is at stake**, before the request is sent: whoever reaches
the box through this uplink loses that path until the change is confirmed,
and a wrong address costs the uplink for the window. An operator on the LAN
keeps the session - the firewall admits only DHCP on the uplink port
([nft.json](../../configs/net/nft.json)).

The Home page lists the link's two settings with the rest of what can be
changed.

**What it works inside**: manifest labels are rendered as text, never as
markup (`webcheck` refuses a DOM-injection sink); a field type the page does
not know renders read-only with that reason, as an unknown fact does; and
`webcheck` counts every file of the bundle, which is 235,514 B in 26 files
of a 262,144 B budget - 26,630 B left. The card, with its strings in two
catalogs, is budgeted at a **net 18 KiB**, with the plugin panel it replaces
counted against it. If it does not fit, material moves under a closed
`<details>`; the cap does not move.

## 10. Facts, health, audit, storage, reset

| what | after |
|---|---|
| fact | the state file says `absent`, `ok`, `failed` or `rejected`, and keeps `v5.uplink.state.v1`, gaining `link`, `plugin`, `version`, `why` and `tls`. **The bus never says `absent`**: `v5uplink` maps it to `unknown` there, as it does today, because `uplink.login` judges `eq:ok` and a box with no plugin would otherwise read `down` - the failure of 2026-11-18 |
| health | `uplink.login` reads `fact:uplink.wan.state`, with its dwell unchanged; `service.v5uplink` is unchanged |
| audit | `/data/v5/logs/uplink.log`: one row per run, as the plugin design's section 12 lists; `/data/v5/logs/control.tsv`: one row per control, with the three words of ADR-0055 |
| storage | the class `hooks`: `/data/v5/plugins`, **8 entries**, **4 MiB**. `v5disk` counts a top-level directory as one entry, so an entry is a package; what is inside one - at most 9 files and 256 KiB - is the runner's to refuse, not the evictor's. The cap came down from 32 MiB with the old binary path (step 8): the directory holds text now, and a class must not evict what the image still takes |
| reset | already right and unchanged: `v5/etc`, `v5/secrets` and `v5/plugins` are removed, so a reset costs the document, the secrets and every package |
| account | `v5plug`, its uid and gid fixed in `rootfs/etc/passwd`: no password record (`!` in `shadow`, as `root` and `toor`), no shell, no home. It opens no password path, because nothing can log in as it |
| process row | the host's argv is no service's, so the health plane does not count it beside `v5uplink` |

## 11. The second link

| unchanged | changes |
|---|---|
| the plugin: a package that declares `wifi` runs the same way | how the link comes up: a station and a supplicant, which the image does not have today, on the one channel its radio allows ([wifi-dual-band-mlo](../investigations/wifi-dual-band-mlo.md)) |
| the document: `links.wifi` has the shape of `links.wan`, and the API's body gains one key | the egress plan: two exits today, a third or a substitute then - the bridge feature's ADR |
| the page: a second card | the events: a station re-associates, and a lease changes, more often than a cable does |
| the plan and its rules | |

For portal authentication to mean anything on that link, the link must be a
**NAT client**, where the station's address is the LAN's address and one
login covers everything - not a layer-two bridge, where every LAN client is
the venue's client and logs in alone.

Both links share one prerequisite. DHCP on a link is today **one bounded
attempt** - `S36wan` runs `udhcpc` for six tries of five seconds, and then
nothing renews the lease - which is right for a boot and wrong for a short
lease. A lease needs an owner that renews it before "DHCP and a plugin" is
promised for a day (section 14).

## 12. Tests

| area | the test |
|---|---|
| document | the checker accepts the smallest document and refuses each rule of section 3 with the rule's name; a `wifi` key is *no such link* |
| rendering | `S36wan`, given the rendered files, installs what the document says: the host test that runs the script against a fake tree today gains the rendered files. A line of `wan.env` the applier does not own survives a render |
| migration | a tree with `wan.env` and `uplink.conf` and no document: the baseline carries the address from `wan.env` only, the login is `none`, no interval crosses, `AUTHD_CMD` is not read and nothing executes, and the old files are untouched; a first trial on that tree has a `.prev` |
| control | check, apply, verify and revert for the domain; the four verify cases of section 7, the DHCP one applied with `lease: false`; a POST with a password writes the secret file, keeps the old one as `.prev`, and the GET says only `set`; the same document with a password restarts the runner, and so does the undo of a trial that wrote one; a settings key the manifest does not declare is the checker's 400; a body in the document's shape, `links` included |
| the window | a trial answers `tentative` and leaves `.pending`; a confirm commits and leaves nothing; the closed window, `keep: false` and a record at engine start each fork a job that restores, **re-renders** and re-applies the previous document and writes `unconfirmed`; a `POST` and a `DELETE` with a pending record are `409 pending`; a `DELETE` that moves the address is a trial; a password changed on trial is back after the undo; `v5uplink confirm` through the socket, and by the file when the socket is silent; the row of a confirm comes from a job, never from the loop; a trial confirmed while the engine counts is not undone; a `.undone` and a `.confirmed` record are recorded once; a `.pending` with no `.prev` deletes nothing, in the undo job and at boot |
| the boot side | `S36wan` with a `.pending`: at boot the previous document is back, **the two files are rendered from it before the script reads them**, and the record is `.undone`; with `--no-boot-undo` (runtime call from `v5wan-apply.sh` or the applier), `.pending` is untouched; with no `.prev`, nothing is deleted and what is there is rendered |
| the engine | an undo never runs in the serve loop: with an applier that takes longer than 15 s in the venue, `web.serve` stays fresh throughout an apply, an undo and a start with a record - ADR-0034's contract test, extended to the undo job |
| the bus | a link with no plugin publishes `unknown`, not `absent`, so `uplink.login` does not read `down` |
| page | the card renders every field type as text; an unknown type is read-only with the reason; the trial view from the GET view's `trial`; no page starts a timer; the bundle under its cap |

The drill: the shipped page's failure sequence; then, from the LAN side, a
change of the wired address confirmed, one left to the window, and one cut
by a soft reboot inside the window - and after that reboot the two rendered
files hold the previous address; and the private plugin's real login.

## 13. The order of work

Each step was one PR: host tests first, then an image and a drill on the
update chain. All eight shipped by 2026-12-05; the numbers stay as the
record of the order.

| step | what |
|---|---|
| 1 | the link in the runner, the old hook still selectable in the transition: per-link files and fact, `uplink.json`, the rendered files, the adoption of the old files, and `hooks` `keep_newest` raised from 2 to 8 |
| 2 | the confinement: the account, the namespaces, seccomp, the limits, the deadline - with a host that only answers |
| 3 | the host: Lua pinned and built, the `v5` table, the budgets, the protocol |
| 4 | the broker: `http`, the clock rule, redaction |
| 5 | the control plane: the domain's new document and deadline, the GET view's `plugins` and `trial`, and the confirm window - the undo job, the socket's `CONFIRM`, the boot-side undo |
| 6 | the page: the card and the trial view |
| 7 | the broker's `eap` |
| 8 | the private plugin ported and proved on the real wire; then the old path deleted, the `hooks` cap lowered to 4 MiB, and the documents flipped |

Step 1 moved no security boundary: it gave the runner its per-link shape
while the program it ran was still the old one. The page's address half
landed after the window (step 6 after 5), never before.

## 14. Open items

1. **A lease needs an owner.** A renewing DHCP client on a link, with the
   events it raises (`address-change`), is its own piece of work and the
   first prerequisite of a WiFi link.
2. **The bundle's headroom** is 26,630 B; the card is budgeted at a net 18
   KiB, and the cap stays.
3. **`wifi`**: which exit the arbiter gives it, and how the station is
   brought up - the bridge feature's ADR.
4. **The box's own address** as the second tentative control: the same
   mechanism, its own round.
5. **Signing and upload** are the plugin design's open items.

## 15. Where the code lives

| file | what changes |
|---|---|
| `rootfs/etc/rc.d/S36wan`, `rootfs/usr/sbin/v5wan-apply.sh` | `S36wan` sources the two rendered files and runs `v5uplink undo-pending` on boot (skipped under `--no-boot-undo`); `v5wan-apply.sh` passes `--no-boot-undo` |
| `src/v5uplink/v5uplink.c` | the runner: the `check`, `render`, `default`, `confirm`, `undo-pending`, `plugins` and `supervise` verbs, one loop per link, and the confinement the host is started in |
| `src/v5uplink/uplinkdoc.c` | pure: the document's parser, checker, renderer and the adoption of the old files |
| `src/v5uplink/pluginmanifest.c` | pure: the package's manifest parser and its refusals |
| `src/v5uplink/pluginbroker.c`, `pluginproto.c` | the broker's HTTP and EAPOL work, over the link; the record grammar under the host |
| `src/v5uplink/pluginsandbox.c`, `pluginseccomp.c`, `pluginredact.c` | the namespaces, accounts and limits; the two filters; redaction of every word a plugin says |
| `src/v5plugin/` | the Lua host: `pluginhost.c` and the `v5` table |
| `src/v5webd/v5webd.c` | the `uplink` domain in the engine: the baseline, `.pending`, the secrets' `.prev`, the undo job, the window on the poll, the `CONFIRM` line on its socket, and the domain's deadline at 45 s |
| `src/v5webd/web_core.c` | the `confirm` route |
| `src/v5webd/upstream.c` | the GET view's `plugins` and `trial` |
| `src/v5netd/v5netd.c` | the plan files of `/run/v5/uplink.d/` instead of one file |
| `rootfs/usr/share/v5web/pages/wan.js`, `pages/home.js`, `api.js`, `i18n/en.js`, `i18n/zh-Hans.js` | the card, the trial view, its calls and its strings |
| `tools/build/build_net.sh`, `tools/build/lua_build.sh` | `v5uplink` links the pinned OpenSSL; the interpreter is built once for `v5plugin` and for the host suites |
| `configs/storage/classes.tsv`, `configs/health/checks.tsv` | the package's class; the fact's new name |
| `rootfs/etc/passwd`, `rootfs/etc/shadow` | `v5plug` |
| [COMPATIBILITY.md](../../COMPATIBILITY.md) | the plugin API's row: v2, and what it dropped |
