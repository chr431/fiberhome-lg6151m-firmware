# ADR-0054: the uplink client is a script on a link: a manifest, an API and a plan - never a root program

> Status: **accepted 2026-12-04** by the Lead. The Lead asked for the uplink plugin
> to be rebuilt with four aims, and delegated the choices to the author: a
> plugin may only authenticate the network; it should be as easy to write as
> an OpenWrt package; it sits in the settings beside static and DHCP; and
> another method is another plugin, not another firmware. This page is the
> written form of those choices. The detail is in two design pages: [the
> plugin](../reference/uplink-plugin-design.md) and [the
> link](../reference/uplink-links-design.md).
>
> **Implemented 2026-12-05.** The runner, the sandbox, the Lua host, the
> broker, the control plane, the page and the `eap` capability shipped; the
> operator's private 802.1X plugin was ported and logged in on the real wire.
> The root program then went in the same round, as decision 12 requires:
> `AUTHD_CMD` is no longer read or executed. An older `uplink.conf` is
> untouched and unread, and the migration adopts the address from `wan.env`
> only - no login and no cadence. [ADR-0019](../archive/adr/0019-uplink-plugin-boundary.md)
> is superseded, and [uplink-plugin](../archive/reference/uplink-plugin.md) and [the
> socket contract](../archive/reference/uplink-socket.md) are historical records.

> V6 applicability: V6 decision pending - ADR-0067 settles the V6 uplink authentication plugin model.

## Context

ADR-0019 drew the boundary and it held. The plugin may say one thing - a
plan - and `v5netd` is still the only writer; a real login proved it end to
end on 2026-11-17, and every failure path was drilled
([uplink-plugin](../archive/reference/uplink-plugin.md), section 9). What ADR-0019
left open on purpose is the form of the plugin itself: `AUTHD_CMD` is a
program `v5uplink` runs **as root**, and the ADR says so - "the mitigation
is the audit row and the plan-only interface, not a sandbox". The operator
who installs one grants it the box.

Four facts decide what can replace it:

- **The kernel can confine it.** The V5 base fragment enables user, pid and
  network namespaces, cgroups and seccomp filters
  ([10-base.conf](../../configs/kernel/fragments/10-base.conf)).
- **The image has no interpreter but ash, and no unprivileged account**:
  `passwd` holds `root` and `toor`. A BusyBox shell is the wrong host for a
  sandbox: with `FEATURE_SH_STANDALONE` every compiled-in applet runs by
  name, whatever the `PATH` says.
- **One small interpreter is affordable.** Lua 5.4.9 with a minimal host,
  cross-built by the pinned musl toolchain: 268,608 B stripped and 111,688 B
  under xz, from 30,173 lines of source in 61 files. The probe is the
  interpreter and six libraries, nothing of the `v5` table: the host will be
  larger by that table's code.
- **The form the GUI needs is already the plugin's.** Today's `uplink.conf`
  has three keys the control plane owns, and "every other key belongs to
  the hook, and V5 never reads it" - so no page can show a setting. A
  manifest that declares the settings is what turns a plugin into a form.

## Decision

**A plugin is a package of text - a manifest and a Lua script - that runs
confined, may act only through an API `v5uplink` owns, and is believed only
as far as one plan.**

1. **A package, not a program.** A plugin is a directory under
   `/data/v5/plugins/<id>/`: `plugin.json` and `.lua` files, nothing else.
   No binary, no symlink, no file over its limit, no key the manifest schema
   does not name.
2. **The manifest is the form.** It declares the plugin's identity, the
   links it runs on, the capabilities it will call and the settings it
   takes, each with a type and a label. The settings page renders exactly
   those, so a new plugin needs no page change.
3. **An API, and nothing else.** The script runs in a host whose whole world
   is one table, `v5`: the link's facts, its own settings, `http` requests
   sent over the link, EAP frames on the link, hashing and encoding, a
   redacted log line, 4 KiB of state, and the plan. It cannot open a file, a
   socket or a program.
4. **Confined by the kernel, not by convention.** The host is a separate
   process under a new system account, in private mount, pid, ipc, uts and
   (empty) network namespaces, under a seccomp allow-list and resource
   limits, with the interpreter's own instruction and memory budgets and
   the runner's deadline.
5. **The plan does not change.** `v5.uplink.plan.v1` is validated as today
   and applied by `v5netd` only
   ([ADR-0007](../archive/adr/0007-network-single-writer.md)). A plugin cannot describe a
   firewall rule, a table, a second interface or a MAC - nor write one into
   a frame: it hands `eap` an EAPOL body, and the runner adds the Ethernet
   header, with the link's own address.
6. **A plugin belongs to a link, not to `eth1`.** The document, the state,
   the plan file and the fact are per link. This round ships one link, `wan`
   (the wired port). A bridged WiFi client is later a second link, not a
   second design.
7. **Lua 5.4, pinned.** One row in `sources.lock`. Only the host binary
   contains the interpreter; `v5uplink` never links it. Text only: bytecode
   is never loaded.
8. **The clock rule.** HTTPS before the first time sync is refused, because
   no certificate can be checked from 1970
   ([time-service](../reference/time-service.md)) - unless the manifest opts
   in, and then the audit row says the certificate was not verified.
9. **Secrets are write-only.** A setting of type `password` is stored 0600,
   handed to the plugin over its own channel, never read back, and redacted
   from every word the plugin says - before the word is cut to its length,
   and in the encodings a portal asks for.
10. **The browser gets the form and the status, and still never the code.**
    This amends [ADR-0026](../archive/adr/0026-gui-plane.md) decision 8 in one respect: the
    page renders a plugin's declared settings and reads its state. No script
    of the plugin reaches the browser, and installing one stays an SSH
    action.
11. **The names change, as the MAJOR change the charter asks for** (it
    freezes `uplink.conf`, `AUTHD_CMD`, `uplink_*` and `plugins.js`). Their
    successors are listed in [the link design](../reference/uplink-links-design.md).
    The plugin API goes from v1 to v2 in [COMPATIBILITY.md](../../COMPATIBILITY.md),
    and the new document carries the old files across, as the charter's N-1
    rule asks.
12. **The root program goes, in the same round.** The new runner lands
    beside the old path; the operator's private plugin is ported and has
    logged in on the real wire; then `AUTHD_CMD` is deleted. No release
    carries both as supported. No deprecation release is owed: the firmware
    is `5.0.0-alpha`, and the charter promises no compatibility between
    pre-releases.

The address half of a link - static and DHCP beside the login, and how an
address change is kept from locking the operator out - is
[ADR-0055](0055-address-controls-are-a-trial.md).

## Consequences

- **Writing a plugin**: a directory, a manifest, one Lua file, and a
  simulator on the workstation. What its author learns is one table of
  functions.
- **What the firmware gains**: one account, one binary (`v5plugin`), one
  pinned source, a broker in `v5uplink` that speaks HTTP and EAP for the
  plugin (it links the pinned OpenSSL, as `v5webd` does), a document, and a
  changed page.
- **The trust base shrinks.** Today it is "whatever the operator's program
  does as root". After it, it is `v5uplink`'s broker, the Lua VM and the
  kernel's confinement - three things with tests, not one program without.
- **The broker is the sensitive code now.** It parses what an untrusted
  process says and speaks HTTP for it; it gets the second reader that
  `web_core.c` gets.
- **New failure words, all visible**: `budget_instructions`,
  `budget_memory`, `http_refused`, `forbidden`, `clock_unsynced`. A plugin
  that is over a limit fails with the limit's name, in the audit row and on
  the page.
- **Cost**: about 262 KiB in the image for the interpreter (measured), plus
  the `v5` table's code; the size of OpenSSL in `v5uplink` (to measure -
  `v5webd` carries the same libraries at 6,623,040 B, 376 KiB under xz);
  and of a web bundle that has 26,630 B left of its 262,144, a net 18 KiB.
- **Documents that flipped when it shipped**: ADR-0019 and
  [uplink-plugin](../archive/reference/uplink-plugin.md) superseded,
  [the socket contract](../archive/reference/uplink-socket.md) rewritten as a
  historical record, matrix rows 33 and 68 re-read.

## Alternatives

- **Keep the program and add seccomp.** A native binary under an allow-list
  is confined, but every plugin is a cross-compiled executable: the least
  convenient form there is, and the one with the most code a reviewer cannot
  read.
- **Shell handlers with a curated toolbox.** It adds nothing to the image,
  and it is what OpenWrt's own protocol handlers are. It was not chosen for
  three reasons: a shell's reach is every applet BusyBox compiled in; a
  broker's structured answers come back as text to be parsed with `sed`; and
  the arithmetic a portal's password encoding needs is written in `awk`. The
  protocol under the script knows no language, so a shell host can be added
  later without changing a plugin.
- **A JavaScript engine.** Larger, with a bigger parsing surface, and
  nothing in the image to share it with.
- **Recipes with no code.** The safest form and the least extensible: a
  template language grows a macro for every portal's encoding until it is a
  poor scripting language - and every macro is a firmware change, which is
  the fourth aim inverted.
- **One protocol list, as OpenWrt has it.** There a protocol does
  everything, so every portal handler also runs DHCP. A portal is "an
  address first, a login second", which is two choices; one list multiplies
  handlers by address modes. Rejected in
  [the link design](../reference/uplink-links-design.md).
- **How the broker gets TLS.** The services are static by rule, so `v5uplink`
  would carry a second copy of OpenSSL, about as much in the image as
  `v5webd`'s (376 KiB under xz, in an image of 18.5 MB). The others: link
  `v5uplink` dynamically and ship the libraries once (a second loader story
  for one daemon); refuse `https` in the broker (a portal behind TLS could
  not be logged in to); delegate TLS to `openssl s_client`, as BusyBox's
  `wget` does ([ADR-0040](../archive/adr/0040-wget-https.md)) - which cannot bind the
  link's device, and a request that may leave by another exit is the thing
  the broker exists to prevent. The second copy is chosen; its size is
  measured in the broker's round.

## What this does not decide

- How a WiFi client link is brought up, and which exit the arbiter gives it:
  the bridge feature's own ADR.
- Whether plugins are signed, and whether the browser may upload one.
- Which EAP methods the first helper set supports.

## Evidence

- (local workstation capture) (README there): the Lua
  size probe - the tarball's SHA-256 as lua.org's listing publishes it, the
  build with the pinned `aarch64-linux-musl-cross` (GCC 11.2.1), and the
  sizes quoted above. It is a measurement, not a pin: the row in
  `sources.lock` is the implementation's to add.
- The rest of this page's facts are in-tree and linked where they are used:
  the kernel fragment, the BusyBox fragment, `passwd`, the release notes of
  alpha.33 for the size of `v5webd`, and `webcheck` for the bundle's.
