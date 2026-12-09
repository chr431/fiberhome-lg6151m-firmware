# Source-Control Boundary (G0)

## 1. Tiers

| Tier | Definition | V5 target |
|---|---|---|
| B0 | immutable boot/hardware firmware | retain, read-only, hash, measure |
| B1 | vendor kernel modules with no source | zero; rebuild from source |
| B2 | vendor userspace daemons/libraries with no source | zero or quarantine <= 3 modem items |
| B3 | calibration/config data | retain as data, read-only, least privilege |
| B4 | vendor-derived source | import, pin commit, mark maintenance risk |

## 2. SC metrics

| Metric | Definition | Target |
|---|---|---|
| SC-1 traceable | every executable/library has a source record or quarantine record | 100% |
| SC-2 source-built | AP-side executable/library bytes built from source, excluding B0 and calibration | >= 95%, all daemons/libs 100% |
| SC-3 no vendor .ko | every loaded module comes from a pinned source tree | 100% |
| SC-4 reproducible | same commit + toolchain -> same sha256, except firmware/signature | kernel + rootfs reproducible |
| SC-5 SBOM/license | every package has SPDX license, version, source; GPL source available | 100% |
| SC-6 isolation | quarantine binaries run least-privilege, no network, audited | 100% |

SC-2 denominator is AP-side executable/library bytes, not the whole image. Modem/WiFi firmware is B0 and does not dilute the metric.

## 3. Budgets

- B2 quarantine: <= 3, reserved for `ccci_mdinit`, `ccci_fsd`, `ccci_rpcd_com` if G3 cannot replace them.
  G3 replaced all three: **B2 is 0**, measured on the box and claimed by
  [ADR-0053](../adr/0053-modem-vendor-exception-ends.md) (2026-12-03).
- Vendor WiFi bundle: one R1 exception, not B2, only if G2 fails; Lead signature required; M6 must state WiFi source is not controlled.
- B0 islands: the boot chain and coprocessor firmware (`lk`, `tee`, `md1img`/`md1dsp`, `spmfw`, `pi_img`, `dpm`, `medmcu`, `sspm`, `mcupm`, `connsys_gnss`), the preloader, and the WiFi firmware/EEPROM set. [ADR-0050](../adr/0050-dual-v5-ab-slots.md) owns the write boundary and the full pair list. [firmware.lock](../../firmware.lock) covers every B0 partition image but `connsys_gnss` (`p14`/`p27`); the preloader has no row either - it lives on eMMC `boot0`/`boot1`, not on a GPT partition. No expansion without an ADR.

## 4. Inventory rules

- `docs/reference/binary-inventory.tsv` is the current inventory.
- CI/`v5check` must fail if a tracked binary is unclassified, if a B1/B2 row lacks source/quarantine, or if a vendor `.ko`/`.so` is added to the repo.
- `firmware.lock` holds hashes only; no firmware binaries.
- `VERSIONS.tsv` holds release/deploy artifacts only; no source rows.

## 5. Acceptance

M6 cannot pass with B1 > 0, B2 > 3, an unsigned vendor WiFi exception, or an unclassified ELF in the final image.
