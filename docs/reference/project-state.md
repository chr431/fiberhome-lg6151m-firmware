# Project state - the dated snapshot (2026-12-08)

> This is the public baseline snapshot complementing [AGENTS.md](../../AGENTS.md)
> section 3. [checklist-state.tsv](checklist-state.tsv) owns what is done (on a
> disagreement the checklist wins), and [VERSIONS.tsv](../../VERSIONS.tsv) records
> public release artifacts starting at `5.0.0-beta.1`.

- **Beta readiness and release signing (2026-12-08).** All functional `must`
  items in [V5_PARITY_MATRIX.md](../archive/reference/V5_PARITY_MATRIX.md) are closed (`0` open at the
  Beta functional gate). Release signing ([ADR-0058](../adr/0058-release-signing.md),
  [release-signing.md](release-signing.md)) is active with public identity
  `v5-release-2026` (`SHA256:gRt7QTx5eg44qE/shuJtma5Q8fgyC4bmGw+eyLV3ZBk`) in
  [release_allowed_signers](release_allowed_signers). Release images (`profile=prod`)
  carry no baked SSH login keys; operator keys are placed at
  `/data/v5/etc/authorized_keys` (or managed through the GUI **SSH access** page)
  and staged into `/etc/dropbear` and `/root/.ssh` by `v5ssh-keys` at boot.
- **Public repository initialization (2026-12-08).** Exported clean source-first
  baseline ahead of `5.0.0-beta.1`: local workstation flash ledgers
  (`_local/flash-state.tsv`), personal SSH login keys, raw bench captures
  (`_local/evidence/`), and pre-beta internal alpha logs are excluded from git.
- **Core platform capabilities at Beta entry:**
  - **Kernel & Boot:** Linux `6.18.44-v5` (base + tracked patches + tracked DTS,
    SquashFS ZSTD level 19 rootfs), symmetric dual-V5 A/B slots
    ([ADR-0050](../adr/0050-dual-v5-ab-slots.md)), signed `.v5u` updates with
    600 s `v5trial` auto-rollback, and hardware `WPS` / `RESET` boot-key handling.
  - **Modem & Radio:** zero vendor userspace binaries (`B2=0`,
    [ADR-0053](../adr/0053-modem-vendor-exception-ends.md)); source-built
    `v5modemd`/`v5rpcd`/`v5mdfs`/`v5mdboot`, `AT+C5GREG?` NR registration, and
    `mt7996e` WiFi 7 MLO using per-board factory EEPROM from `fh_data`.
  - **Network, GUI & Observability:** `v5netd` single-writer network plane with
    `nftables` SW `flowtable` offload, `v5statsd` `ctnetlink` accounting,
    confined Lua uplink plugins ([ADR-0054](../adr/0054-uplink-plugin-is-a-script-on-a-link.md)),
    `v5webd` Primer GUI with OpenSSL `PKCS5_PBKDF2_HMAC` authentication, and
    severity-banded crash/log retention ([ADR-0056](../archive/adr/0056-crash-retention-and-log-plane.md)).

- **Capability status:** 0 of 75 rows done (0.0%), weighted 32.2%,
  48 partial, 24 todo, 54 must rows open (0 blocked). Regenerate before
  quoting it: `python3 tools/checklist/checklist.py check`;
  `make checklist-views` for the page and the PNG in `out/checklist/`.
  All 75 rows are currently derived from [V6_PARITY_MATRIX.md](V6_PARITY_MATRIX.md)
  v0 pending V6 device verification.

**Maintenance rule: this section is a dated snapshot, not a description.** Any
change that moves a capability, closes or opens a gate, or ships a public
release updates the matching bullet and bumps the date in the heading in the
same pull request. When this section and the checklist disagree, the checklist
wins.
