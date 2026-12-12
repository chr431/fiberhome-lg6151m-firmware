# ADR-0067: the V6 uplink authentication contract - a netifd protocol handler, version 3

Status: **accepted 2026-12-12**

> Amended by [ADR-0068](0068-v6-lead-rulings-on-stock-return-portal-and-scope.md):
> `v3` permits broader helper permissions and session-only / captive-portal
> handling for future WiFi bridging.

## Context

[ADR-0054](0054-uplink-plugin-is-a-script-on-a-link.md) replaced V5's root
program with a package of text: a manifest and a Lua script under
`/data/v5/plugins/<id>/`, run in a confined host whose whole world is one
table, believed only as far as one plan (`v5.uplink.plan.v1`), and applied by
`v5netd` alone. Its API is v2 in [COMPATIBILITY.md](../../COMPATIBILITY.md).
V6 has no `v5netd`, no `v5uplink`, no Lua host and no `/data/v5` plugin
directory; its network plane is `netifd`, and an uplink login on OpenWrt is a
protocol handler.

Measured on 2026-12-12:

- The V6 tree carries no uplink authentication package, protocol handler or
  manifest. The V6 parity matrix's uplink row is `open`, and its GUI-plugin row
  says the LuCI app is a native package, not a plugin
  ([V6_PARITY_MATRIX.md](../reference/V6_PARITY_MATRIX.md) rows 33 and 68).
- `COMPATIBILITY.md` has no V6 row; it says V6's plugin API is "undefined
  pending ADR-0067", and its V5 rows stop at v2. There is no public statement
  of what a V6 plugin implements.
- The first V6-era uplink package exists in the operator's private plugin
  repository, committed on 2026-12-11: an OpenWrt package with a `netifd`
  protocol `dot1x_md5`, a helper binary, and a LuCI protocol page. Its README
  still documents the V5 one-shot plugin and its `v5.uplink.plan.v1` output;
  its package does not name a contract version. The two repositories therefore
  describe different interfaces for the same job.

ADR-0054 left three things open on purpose: whether plugins are signed,
whether the browser may upload one, and which EAP methods the first helper set
supports. This ADR carries those open, and adds the V6 form.

## Decision

1. **The runner is `netifd`, and the plugin is a `netifd` protocol handler
   package.** A V6 uplink authentication plugin is an OpenWrt package that
   installs `/lib/netifd/proto/<proto>.sh`, a helper program or script, and a
   LuCI protocol page at `/www/luci-static/resources/protocol/<proto>.js`.
   The handler implements `proto_<proto>_init_config`, `proto_<proto>_setup`,
   `proto_<proto>_renew` and `proto_<proto>_teardown`; `setup` validates the
   operator's options, starts the helper with `proto_run_command`, and reports
   success with `proto_init_update`/`proto_send_update` or failure with
   `proto_notify_error`/`proto_block_restart`. The helper authenticates at
   layer two and exits or stays as the protocol's session process.

2. **The plugin authenticates the link and may set only that interface's own
   configuration.** The allowed output is the interface's address, prefix,
   gateway, DNS and metric - and only values the operator declared in the
   interface's configuration. The plugin may not touch another interface, the
   firewall, a route outside its interface, or a MAC; it may not write the
   kernel. `netifd` remains the single writer, which is the V6 form of
   ADR-0054 decision 5's rule that the plan is applied by the network plane
   and not by the plugin. V6 does not carry V5's split between a login and an
   address mode: `netifd` has one protocol per interface, so a handler that
   authenticates and then applies the interface's own address from
   operator-declared options is conformant. A session-only profile - login
   first, address by a second mechanism on the same interface - is **proposed
   and open**; the first profile is authentication plus the interface's own
   address.

3. **The contract is version 3, and one string names it.** V5's plugin API is
   v2; the V6 form is a MAJOR change - a different runner, a different plugin
   form and no plan document - so the contract is **v3**, identified by the
   string `lg6151m.uplink.contract.v3`. The public side names it in this ADR
   and will name it in `docs/reference/uplink-contract.md` and in the V6 row
   of `COMPATIBILITY.md`; the private side must name the same string in its
   package metadata (`LG6151M_UPLINK_CONTRACT:=v3`) and in its README. Neither
   side links the other's files: the version string is the interface between
   the repositories. A package that implements a different contract version is
   not a V6 plugin, and a public document that names a different version is
   not this contract.

4. **The interface is the declared options plus the handler's status, not a
   script API.** The handler declares the settings the operator may set
   (`username`, `password`, an address, a gateway, a tail address, a server
   address, a DNS list, a metric and the retry timings are the first profile's
   set); the LuCI page renders exactly those, so a new method is a new package,
   not a new firmware. The helper receives its configuration in a file with
   mode 0600, never in `argv` and never in the environment; it redacts the
   password from every log line; it removes the file on teardown. The
   password is also in the interface's `uci` configuration, which is
   root-readable; the contract does not claim a secret store the platform does
   not have.

5. **The V5 Lua host, the `v5` table and the plan schema are not carried.**
   The V6 contract has no interpreter, no `v5.include`, no `v5.uplink.plan.v1`
   document and no `/data/v5/plugins` directory. The substance of ADR-0054
   carries: the plugin authenticates only, the operator's declared settings
   are the form, secrets are write-only where the platform allows it, the
   plugin is per link, and the network plane applies the result. The V5
   conformance tests and the Lua simulator are V5's and stay on
   `release/5.0`.

6. **There is no general plugin plane in V6.** The LuCI app is a native
   package; there is no loader, no browser upload and no plugin directory.
   The uplink authentication contract is the only extension point, and it is
   an OpenWrt package like any other (V6 parity row 68). A future plugin
   plane is a new decision, not an extension of this one.

7. **What enforces this.**
   - The public contract document, `docs/reference/uplink-contract.md`, lands
     with the V6 uplink documentation change and states the version, the
     handler functions, the declared options, the allowed output, the secret
     handling and the conformance checklist. `COMPATIBILITY.md` gains a V6 row
     that names `v3` only when a V6 release exists; until then the row stays
     absent and the note points at this ADR.
   - A `contracts` test, `test_uplink_contract_v3`, refuses a contract
     document without the version string, a `COMPATIBILITY.md` V6 row whose
     plugin API is not `v3`, a handler in the public tree that declares a
     different version, and a declared default that carries a public DNS
     resolver literal (ADR-0064 decision 7).
   - The private package's own test checks its side: the package metadata
     declares `v3`, the protocol name is unique, the declared options match
     the LuCI page, and the helper's config file is 0600 and redacted. The
     public repository cannot run that test and does not claim to; the version
     string and the conformance checklist are what the two sides share.

## Consequences

- **A plugin is an OpenWrt package, not a program with a private protocol.**
  Its author writes a protocol handler and a LuCI page; the operator installs
  it the way any package is installed; the interface it must satisfy is the
  one `netifd` already defines plus the contract's allowed output.
- **The contract is smaller than V5's.** No interpreter, no sandbox host, no
  plan document, no plugin directory. What it loses in confinement it gains
  in being the platform's own form: `netifd` supervises the handler, `uci`
  holds the settings, and the LuCI page is the form. The confinement question
  is not answered by this ADR; it is a per-package decision and it is open.
- **The version string is the only cross-repository object.** The public side
  can say what v3 is and check its own documents; the private side can declare
  v3 and check its package. Neither has to vendor the other's code, and a
  version mismatch is visible on both sides without a link.
- **The first package of this contract must change to claim v3.** The V6-era
  package in the operator's private repository still documents the V5 plan,
  names no contract version, and defaults its DNS to two public resolvers
  (read on 2026-12-12). Those are conformance failures against decisions 3, 4
  and 7, not cosmetic differences.
- **What is given up.** V5's kernel sandbox and Lua host are not carried; a
  V6 handler runs with the privilege the package gives it. The session-only
  profile is not defined yet, so a method that authenticates before an address
  exists needs the first profile's address options or a later decision.

## Alternatives

- **Keep the V5 Lua host and port it to OpenWrt.** Rejected: it adds an
  interpreter and a second runner beside `netifd`, and V6's network plane
  already owns the interface. The V5 host stays with V5 on `release/5.0`.
- **Make the plugin a `netifd` protocol that only authenticates and cannot set
  an address.** Rejected for the first profile: `netifd` has one protocol per
  interface, and an 802.1X link that gets a static address after login has no
  second place to put it. The handler may set the interface's own address from
  operator-declared values; it may not invent one.
- **Call the V6 contract v2 and say the form changed.** Rejected: a MAJOR
  change is what the compatibility rules require, and a plugin author who
  reads "v2" would expect the V5 Lua interface. v3 is the honest number.
- **Leave the version to each package's `PKG_VERSION`.** Rejected: a package
  version says which release of the package it is, not which interface it
  implements. The contract version is a separate string precisely so the two
  repositories can agree on the interface without agreeing on a release.
- **Define a general plugin plane while defining the uplink contract.**
  Rejected: V6 has no loader, no upload and no plugin directory, and a general
  plane would need its own threat model. The uplink contract is the one
  extension point (V6 parity row 68).
