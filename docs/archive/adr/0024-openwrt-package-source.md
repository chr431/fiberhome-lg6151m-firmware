# ADR-0024: OpenWrt is a package and library source, not the base
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0024-openwrt-package-source.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-18** (Lead direction; feasibility audit the same
day, evidence (local workstation capture)).

## Context

The question was raised whether V5 should rebase onto OpenWrt instead of its
hand-assembled userspace. The audit behind this ADR found:

- The kernel already comes from OpenWrt-adjacent sources: the pinned
  `openwrt-mt6990` community fork (donor of the MT6990 overlay,
  [sources.lock](../../../sources.lock)) plus the vanilla 6.18.44 tarball plus
  12 tracked V5 patches. What is *not* OpenWrt is everything above the
  kernel: BusyBox init, `v5super` (ADR-0005), the `rc.d` boot chain, and 27
  static-musl C daemons, with no dynamic loader in the image at all.
- OpenWrt is already a *source* in practice without a decision naming it:
  the ap-mld hostapd build is OpenWrt master pins plus the OpenWrt patch
  series, and the dnsmasq pin matches the OpenWrt PKG_HASH. Meanwhile
  [package-baseline.md](../reference/package-baseline.md) still carries
  `not-packaged` exceptions (iproute2, ca-certificates).
- Upstream OpenWrt has no MT6990 target, so "fork upstream directly" is not
  an available option; the choice is depending on the community fork versus
  owning the overlay, and today's build already leans to the latter.
- A full-base migration is technically possible but was rejected for this
  cycle: it conflicts with ADR-0007 (`v5netd` is the only network writer;
  netifd holds the same role), forces a whole-baseline regression of the 40
  proved checklist rows under [the substitution
  protocol](../reference/substitution-protocol.md), rewrites the rcS chain
  that the four-fold p26 gate and ADR-0014 sit on, and would deepen
  dependence on a single-maintainer fork.
- OpenWrt applications do not need the base: they need a musl dynamic
  runtime, the libubox/libubus/libuci library set, and a running `ubusd` -
  all satisfiable additively on the current image.

## Decision

1. **OpenWrt is a package and library source, not a base.** Standard
   components are built from pinned sources - the pinned
   `openwrt-mt6990` fork at its pinned commit, or hash-verified upstream
   tarballs (the dnsmasq-2.93 pattern) - recorded in
   [sources.lock](../../../sources.lock) with license, and built static-musl
   where practical. The init system, `v5super`, the boot chain and the
   p25/p26/LK image pipeline are unchanged by this decision.
2. **A compatibility plane for OpenWrt applications exists in the image.**
   The image ships the dynamic musl runtime (`ld-musl-aarch64.so.1` +
   `libc.so`), the libraries libubox (with blobmsg), libubus and libuci
   built from the pinned fork commit, and `ubusd` as a supervised service
   (`ubusd.svc` under `v5super`, one instance, judged by a health row - the
   `dnsmasq.svc` precedent).
3. **The plane does not own domains.** netifd is not adopted - `v5netd`
   remains the only network writer (ADR-0007); procd is not adopted
   (ADR-0005 stands, the spike stays open); dnsmasq and firewall
   configuration stay with the V5 renderers. No OpenWrt service writes
   kernel or V5 configuration state.
4. **LuCI, uhttpd and rpcd are not part of this decision.** The GUI rows
   (66-68) keep their own decision. A future adapter in which V5 services
   publish netifd-compatible read-only ubus objects is a permitted spike,
   not a commitment, and must not become a second writer.
5. **Application admission rules.** An OpenWrt application enters the image
   only if it is (a) source-built from a pinned source in
   [sources.lock](../../../sources.lock); (b) started through a `.svc` manifest
   or an `rc.d` script, never a procd-only assumption; (c) judged by the
   health plane (ADR-0018); (d) inside the `/data` budget (ADR-0017) if it
   writes; (e) inside the port surface (checklist row 64) and the input
   allowlist. An application that requires netifd-owned ubus objects, rpcd
   sessions or hotplug events is out of scope until a separate decision.
6. **Fork posture.** The fork stays a pinned donor, never an upstream to
   track: security backports are cherry-picked deliberately into the pin or
   replaced by upstream tarball pins (the hostapd precedent), and no vendor
   package from the fork enters the image (this keeps ADR-0002's intent and
   the `v5check` binary policy).
7. **Delivery is tracked.** Checklist rows 73 (package and library plane)
   and 74 (application compatibility) carry the work;
   [packages/package-baseline.tsv](../../../packages/package-baseline.tsv)
   gains a row with the first build of each component, retiring the
   `not-packaged` exceptions one at a time.

## Consequences

- The rootfs gains a dynamic-libc directory and three libraries (order of
  1-2 MiB; exact sizes quoted in the baseline at first build) - well inside
  the 128 MiB budget. Dynamic linking introduces a libc-ABI coupling; it is
  bounded by building the runtime, the libraries and their consumers from
  one toolchain generation pinned in
  [toolchain.lock](../../../toolchain.lock).
- Nothing that runs today is replaced, so the substitution protocol's
  whole-baseline regression is not triggered by this ADR; it applies when a
  running component is later swapped (for example `v5wifid` retiring in
  favour of a source-built `iw`).
- ADR-0002 is superseded: its full-base proposal (OpenWrt rootfs, procd/
  ubus hotplug, a v5 feed) is closed without acceptance; this ADR keeps the
  part of it that already proved itself - the fork as a pinned source.
- `v5health` gains a `service.ubusd` row with the first image that ships
  the plane; the health registry's process rows judge the translated
  manifests, so an OpenWrt application is judged exactly like a V5 one.

## Alternatives

- **Full OpenWrt base (buildroot, procd/ubus, netifd, a v5 feed).**
  Rejected: the netifd-vs-`v5netd` single-writer conflict, a 40-row
  whole-baseline regression under the substitution protocol, a rewritten
  rcS chain under the four-fold gate, and deeper dependence on the
  community fork. Revisit only if a future need (for example LuCI) is
  Lead-signed and the plane below proves insufficient.
- **Fork upstream OpenWrt directly.** Unavailable: upstream carries no
  MT6990 target; the SoC support exists only in the pinned community fork.
- **Status quo (hand-build everything).** Rejected: it leaves the
  `not-packaged` exceptions open, has no package path for standard
  components, and gives OpenWrt applications no answer at all.
