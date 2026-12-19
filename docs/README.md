# LG6151M Documentation

Start here:

- [V6 architecture](architecture.md) - `main` builds the OpenWrt-based V6 system only.
- [V6 parity matrix](reference/V6_PARITY_MATRIX.md) - the 75-row requirements and live status.
- [V6 OpenWrt overlay](../openwrt/README.md) - pinned base, declarative overlay, feeds and build commands.
- [V6 security baseline](adr/0064-v6-security-baseline.md) - transport, first-boot access and exposed services.
- [V6 update chain](adr/0061-v6-update-chain.md) - signed bundle, trial boot and slot gate.
- [Charter](charter.md) - repository governance, docs/tools/version discipline.
- [Local layout](reference/local-layout.md) - the `_local/` registry: what lives where, who owns it.
- [What `docs/archive/` means](archive/README.md) - documents retired on `main`, and where their authoritative copies are.

The catalog below also indexes dated investigations, incident records and
accepted ADRs. A historical record may describe the frozen V5 product or an
earlier V6 design; it is evidence of that date, not an operating instruction
for `main`. The frozen V5 tree, its access contract and its tools live on
`release/5.0`; this branch builds V6 only. Only the two strings in
[the interop registry](../openwrt/interop-surface.tsv) are V6's registered V5
compatibility surface.

## Catalog

<!-- DOCINDEX:BEGIN -->
### Start here

- [Access to a V6 development device](access.md)
- [V5 Complete Roadmap v1.3 (Attended / No New Hardware / Optional ADB)](roadmap.md)
- [V5 Repository Charter: Documentation, Tooling, and Release Discipline](charter.md)
- [V6 Architecture](architecture.md)

### Decisions

- [ADR-0001: New V5 repository](adr/0001-new-repository.md)
- [ADR-0003: p39 and full-disk restore exception](adr/0003-p39-disaster-restore.md)
- [ADR-0004: Vendor WiFi exception budget](adr/0004-vendor-wifi-exception.md)
- [ADR-0005: Service supervision without procd in the P2 skeleton](adr/0005-service-supervisor.md)
- [ADR-0012: Source-built WiFi and modem implementation boundary](adr/0012-source-built-implementation-boundary.md)
- [ADR-0013: Wired Ethernet follows the vendor SGMII contract](adr/0013-ethernet-sgmii-vendor-contract.md)
- [ADR-0014: a completed boot clears LK's TRY_A](adr/0014-boot-success-handshake.md)
- [ADR-0015: image provenance - flash-state.tsv and tool-enforced expectations](adr/0015-image-provenance.md)
- [ADR-0016: USB device mode is a point-to-point management link](adr/0016-usb-device-mode.md)
- [ADR-0017: a budget with one owner, enforced at boot and at write time](adr/0017-storage-budget.md)
- [ADR-0018: one health plane - a registry of checks, four values, and bounded verbs](adr/0018-health-plane.md)
- [ADR-0020: one default path at a time, and the policy that chooses it](adr/0020-default-path-arbitration.md)
- [ADR-0022: the guest plane is a second bridge, not a second firewall](adr/0022-guest-plane.md)
- [ADR-0023: the board DT is a tracked source file, not a patch set](adr/0023-board-dts-in-git.md)
- [ADR-0025: the update chain - signed bundles, a two-phase apply, and a floor against rollback](adr/0025-update-chain.md)
- [ADR-0037: key custody is one encrypted archive, not a keyring](adr/0037-key-custody.md)
- [ADR-0041: g18 is the long-lived kernel - one field profile, a carried module set, and what may trigger another generation](adr/0041-g18-one-field-profile.md)
- [ADR-0042: a completed boot arms the kernel's own reset](adr/0042-completed-boot-arms-reset.md)
- [ADR-0043: the Reset key restores the image's defaults, after ten seconds](adr/0043-reset-key.md)
- [ADR-0044: the POWER key shuts the box down cleanly, held for four seconds](adr/0044-power-key.md)
- [ADR-0045: the test discipline - one venue, four tiers, a budget, and ten rules](adr/0045-test-discipline.md)
- [ADR-0046: a kernel build proves its source - the recipe is tracked, the tree is a cache, and every stage checks a content identity](adr/0046-kernel-build-proves-its-source.md)
- [ADR-0047: source-built MIPC asynchronous IND and netagent for MD1's own interfaces](adr/0047-modem-ims-netagent.md)
- [ADR-0048: the modem's configuration databases are mounted read-only at boot](adr/0048-modem-configuration-databases.md)
- [ADR-0050: dual-V5 A/B slots and the phased path off the serial console](adr/0050-dual-v5-ab-slots.md)
- [ADR-0051: Stock <-> V5 Round-Trip Tooling — What Each Direction Writes, Mandatory Backups, and How Stock Return Is Triggered](adr/0051-stock-v5-round-trip.md)
- [ADR-0052: version names are the charter's ladder, in all three mirrors](adr/0052-version-ladder-grammar.md)
- [ADR-0053: the modem's vendor exception ends - B2 is zero](adr/0053-modem-vendor-exception-ends.md)
- [ADR-0054: the uplink client is a script on a link: a manifest, an API and a plan - never a root program](adr/0054-uplink-plugin-is-a-script-on-a-link.md)
- [ADR-0055: an address control is a trial - it holds only when the operator confirms it](adr/0055-address-controls-are-a-trial.md)
- [ADR-0058: release signing is a separate SSH identity; the device update key is not a download key](adr/0058-release-signing.md)
- [ADR-0059: legally redistributable full-image releases with minimal device-local dependencies and bit-for-bit from-zero reproducibility](adr/0059-reproducible-from-zero-release-images.md)
- [ADR-0060: V6 OpenWrt base and platform/userspace split](adr/0060-v6-openwrt-base-and-platform-split.md)
- [ADR-0061: the V6 update chain - one signed bundle, one trial, and a slot gate with a name](adr/0061-v6-update-chain.md)
- [ADR-0062: one platform source, a decoupled V5 service plane, and a naming contract](adr/0062-platform-layer-and-naming.md)
- [ADR-0063: generations are separated by git ref, not by directory or build flag](adr/0063-generation-model-by-reference.md)
- [ADR-0064: the V6 security baseline - transport, first-boot access, the exposed set and DNS](adr/0064-v6-security-baseline.md)
- [ADR-0065: the V6 kernel profile - one field profile, carried hardening, fail-closed merge, and DTS convergence](adr/0065-v6-kernel-profile.md)
- [ADR-0066: the V6 base tree is a pin plus a declarative overlay, and "reproducible" means identical content, not identical bytes](adr/0066-base-tree-pin-and-declarative-overlay.md)
- [ADR-0067: the V6 uplink authentication contract - a netifd protocol handler, version 3](adr/0067-v6-uplink-auth-contract.md)
- [ADR-0068: V6 Lead rulings on stock round-trip, portal uplink permissions, and native OpenWrt scope](adr/0068-v6-lead-rulings-on-stock-return-portal-and-scope.md)
- [ADR-0069: first-boot authority is wired-only; Wi-Fi opens with per-device PSKs](adr/0069-v6-firstboot-wifi-gate.md)

### Runbooks

- [Cutting a release: the directory, the signed tag and the gate of charter 5.3](runbooks/release.md)
- [Cutting a V6 release: build, CVE view, signed manifest, and tag](runbooks/release-v6.md)
- [E1 Serial-Deaf Drill](runbooks/e1-serial-deaf.md)
- [E2 Bad-Rootfs Injection Drill](runbooks/e2-badrootfs.md)
- [First image: from a clone to a tested box](runbooks/first-image.md)
- [Guest isolation drill (N05): the visitor reaches the internet and not this box](runbooks/guest-isolation-drill.md)
- [LK Bootctrl Tool](runbooks/lk-bootctrl.md)
- [LK serial console: catching the bootloader and getting a root shell](runbooks/lk-raw-shell.md)
- [Recovery Runbook: Dual-V5 A/B and Disaster Serial Fallback](runbooks/recovery.md)
- [Reset key runbook: the press probe, the image, the drill](runbooks/reset-key.md)
- [Retired pre-V6 image-build runbook](runbooks/image-build.md)
- [Stock and V5: the round trip](runbooks/stock-v5-round-trip.md)
- [The dev loop: climb the ladder, and pay for an image only when you must](runbooks/dev-loop.md)
- [The drill: the flash loop of last resort](runbooks/drill.md)
- [The gateway GUI: first sign-in, reset, lockout](runbooks/gui-access.md)
- [Update runbook: applying a signed bundle on the box itself](runbooks/update.md)
- [V4 Performance Baseline (P0.1b, night window only)](runbooks/performance-baseline.md)
- [V6 Drill and Acceptance Runbook (DR-1 to DR-10)](runbooks/v6-drill.md)
- [Working from the vendor slot (slot B, vendor forensics only)](runbooks/vendor-slot-operations.md)

### Reference

- [An uplink is a link: the document, the controls and the page (design)](reference/uplink-links-design.md)
- [Board and vendor-system facts inherited from V4](reference/board-facts.md)
- [Build inputs: what a clean image build needs, and what it does not own](reference/build-inputs.md)
- [Capability checklist: sources, states and views](reference/checklist.md)
- [Dual-V5 A/B slots and serial-free operations: engineering design](reference/ab-slot-and-serial-free-design.md)
- [How a p25 boot image is signed](reference/boot-image-signing.md)
- [Kernel and Build Config Matrix](reference/config-matrix.md)
- [Kernel build governance: trees, build directories, generations, and the identities that bind them](reference/kernel-build-governance.md)
- [Key custody: what must survive, and how it is rebuilt](reference/key-custody.md)
- [Legal and License Review (P0.6b)](reference/legal-review.md)
- [MT6361 regulator map (recovered) and the modem RF rails](reference/mt6361-regulator.md)
- [Project state - the dated snapshot (2026-12-19)](reference/project-state.md)
- [Release signing: the key, the manifest, and how a user verifies a download](reference/release-signing.md)
- [Reproducible full-image releases and minimal device dependencies: engineering design](reference/reproducible-full-image-release-design.md)
- [Retired pre-V6 boot-order contract](reference/boot-order.md)
- [Retired pre-V6 build-environment note](reference/build-environment.md)
- [Retired pre-V6 control-plane contract](reference/control-plane.md)
- [Retired pre-V6 gateway GUI contract](reference/gui-plane.md)
- [Retired pre-V6 log-plane contract](reference/logging.md)
- [Source-built modem readiness and data-call codec](reference/source-built-modem-readiness-codec.md)
- [Source-Control Boundary (G0)](reference/source-control.md)
- [The /data storage budget: what is capped, who enforces it, and how often](reference/storage-budget.md)
- [The `_local/` layout: what lives where, and who owns it](reference/local-layout.md)
- [The case register: every physical name, where it is, and what it does](reference/board-io-registry.md)
- [The CVE gate: what `make check` must be able to prove about the SBOM](reference/cve-gate.md)
- [The listening surface: X01 audited on the box (2026-11-18)](reference/port-surface.md)
- [The test discipline: one venue, four tiers, a budget, and ten rules for what a test may assert](reference/test-discipline.md)
- [The uplink plugin, second generation: package, runtime and API (design)](reference/uplink-plugin-design.md)
- [Time service policy (v5timed)](reference/time-service.md)
- [V5 Reliability Contract](reference/reliability.md)
- [V6 `luci.lg6151m` RPCD Handler Validation Audit](reference/v6-rpcd-audit.md)
- [V6 Parity Matrix (synced with `main`, 2026-12-14)](reference/V6_PARITY_MATRIX.md)
- [V6 Uplink Authentication Contract (`lg6151m.uplink.contract.v3`)](reference/uplink-contract.md)
- [Vendor components and their replacement state](reference/vendor-components.md)
- [What the gates can prove, and what they cannot](reference/gate-semantics.md)

### Investigations

- ["dnsmasq ran as several instances": its own TCP workers, counted, and a restart that was a kill](investigations/dnsmasq-workers.md)
- [A pulled SIM leaves a dead bearer advertised as the default path](investigations/sim-absent-and-bearer-supervision.md)
- [Dual-band and WiFi 7 on the source mt7996e: it works, and what it took](investigations/wifi-dual-band-mlo.md)
- [Dual-V5 A/B and the serial console: is daily development off COM6 yet? (the 2026-12-02 audit)](investigations/ab-slot-serial-free-audit-2026-12-02.md)
- [Equivalence audit of the replaced vendor components](investigations/vendor-replacement-equivalence.md)
- [GUI login latency: 1.45 s of scalar PBKDF2, and the 1 s client recovery it causes](investigations/2026-12-06-gui-login-latency.md)
- [Investigations](investigations/README.md)
- [LAN clients could not reach each other: the firewall was handed every bridged frame](investigations/lan-clients-cannot-talk.md)
- [LAN/ETH TX stall and modem downlink stall (recovered in g21; the TX stall's lost completion is still sought - 0018 to 0020)](investigations/eth-tx-and-modem-dl-stalls.md)
- [Low-DRAM (`0x80000000..0x8001ffff`) SLUB corruption hardware isolation](investigations/2026-12-17-low-dram-slub-corruption-isolation.md)
- [mipc_wan_cli: what the vendor client actually does](investigations/mipc-wan-cli-behavior.md)
- [One fact, one verdict: the 2026-11-18 flap and the false red](investigations/health-verdict-flap.md)
- [P1.2 wired LAN: the AN8855 DSA nodes missing from the LG6151M DTS](investigations/dsa-an8855.md)
- [P2 service plane: supervisor, state, logs, health, config](investigations/p2-service-plane.md)
- [P3 network skeleton](investigations/p3-network-skeleton.md)
- [P4 WiFi: source mt76/mt7996e on the MT7992 radio](investigations/p4-wifi.md)
- [P5 Modem: CCCI, CCMNI and MIPC control-plane skeleton](investigations/p5-modem.md)
- [P6.1 USB gadget management network: why the USB-C port cannot carry RNDIS today](investigations/usb-net.md)
- [Prod SSH key staging: the stager order, both paths, and the tmpfs mode](investigations/2026-12-08-prod-ssh-key-staging.md)
- [SMS +CME ERROR: 331: handoff after four sessions](investigations/sms-ims-331-handoff.md)
- [SMS has no domain under V5: the netagent's contract, the modem's missing databases, and what is still open](investigations/modem-ims-netagent.md)
- [SoC/Modem/FE root cause of `0x80000000..0x80017fff` (`5a 0a 50 5a`) corruption](investigations/2026-12-17-soc-modem-low-dram-root-cause.md)
- [Source-built WiFi implementation status and remaining runtime gaps](investigations/source-built-wifi-implementation.md)
- [Source-first exit findings - attended vendor-first window](investigations/attended-source-first-findings.md)
- [Static substitution audit: what the vendor components do that V5's do not (SMS/IMS focus)](investigations/substitution-audit-2026-11-30.md)
- [Stock to Current V5 Image: Shortest Two-Hop Path and the Missing Stock-Upload Tool (2026-12-02 Analysis)](investigations/2026-12-02-stock-to-current-image-path.md)
- [The 24 h soak on alpha.38: the fallback carried the box, and one row judged a path nobody used](investigations/soak24-alpha38.md)
- [The 32B-record SIGSEGV family: root cause and verdict (2026-12-04)](investigations/2026-12-04-sigsegv-root-cause.md)
- [The 5G downlink stalls after ~5.7k packets](investigations/wan-downlink-stall.md)
- [The board's RTC: an MT6685 cell, and it restarts at power-on](investigations/rtc-hardware.md)
- [The boot check said FAILED on a boot that worked](investigations/boot-check-window.md)
- [The bottom 1G port passed no frames (resolved)](investigations/eth-1g-port-open.md)
- [The box wedged at 10:36: what the evidence says, what was fixed, what is open](investigations/wedge-2026-11-23.md)
- [The ca-certificates bundle builds from the Debian source the fork packages](investigations/ca-certificates-host-build.md)
- [The fact table that filled on the way to 13 services](investigations/state-table-saturation.md)
- [The first application through ADR-0024's five rules: urngd](investigations/openwrt-first-app-urngd.md)
- [The full iproute2 builds static for musl, and two musl facts came out](investigations/iproute2-host-build.md)
- [The hardware surface comes up: LEDs, telemetry, watchdog, time (2026-11-17)](investigations/hw-surface-bringup.md)
- [The image's tc could not shape anything: a static build's empty module registry](investigations/tc-static-registry.md)
- [The kernel cannot be rebuilt from what is tracked: the 2026-11-24 config audit](investigations/kernel-config-audit-2026-11-24.md)
- [The LAN stack moves into the image: br-lan, AP, DHCP and NAT from the boot chain](investigations/gateway-and-ap-bringup.md)
- [The OpenWrt compatibility plane builds from the fork-pinned commits](investigations/openwrt-plane-host-build.md)
- [The radio went silent at 18:12: p25 and p26 drifted apart](investigations/wifi-radio-dead-2026-11-20.md)
- [The supervisor boot storm: two start points, dead supervision from second 4](investigations/supervisor-boot-storm.md)
- [The two vendor CCCI services: RPC and the file service](investigations/ccci-rpcd-fsd.md)
- [The vendor iw is replaced by v5wifid, and what the device taught it](investigations/iw-replacement.md)
- [The vendor slot reverts slot A: re-confirmed with byte evidence](investigations/ab-slot-vendor-overwrite.md)
- [The wired ports are split into a LAN and an uplink](investigations/wired-lan-wan-split.md)
- [USB capability survey: what this port can carry, and what each function needs](investigations/usb-capability.md)
- [V5 to Pure Stock: Shortest Two-Step Serial-Free Return Path (2026-12-03 Analysis)](investigations/2026-12-03-v5-to-stock-return-path.md)
- [v5netd runs on the box: the writer, the MAC, and three defects it found](investigations/netd-device-adoption.md)
- [wget could not fetch one URL: the image had no `/etc/services`](investigations/wget-services.md)
- [What a deploy costs, measured](investigations/deploy-cost.md)
- [What the replaced vendor daemons did that V5's replacements do not](investigations/vendor-replacement-gaps.md)
- [What the vendor CCCI bootstrap does, and what V5 does instead](investigations/ccci-mdinit-behaviour.md)
- [What vendor code is left, and what it costs to replace](investigations/vendor-residual-and-replacement.md)

### Incidents

- [2026-11-18: the health plane read a status client as a second daemon](incidents/2026-11-18-health-process-identity.md)
- [2026-12-02: uncommanded reboot on alpha.41 from SLUB corruption during dpmaif TX release](incidents/2026-12-02-dpmaif-tx-slub-panic.md)
- [2026-12-15: uncommanded reboot on V6 Slot B from SLUB folio-theft panic](incidents/2026-12-15-v6-slub-folio-theft-panic.md)
- [Incidents](incidents/README.md)

### Releases

- [Release 5.0.0-beta.1](releases/v5.0.0-beta.1.md)
<!-- DOCINDEX:END -->
