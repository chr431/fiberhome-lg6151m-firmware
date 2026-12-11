# Binary Inventory (P0.6a / G0)
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/binary-inventory.md`; see [what `docs/archive/` means](../README.md).

> This is the V4 baseline inventory. It is evidence for the source-control boundary, not a V5 dependency list.
> Machine-readable data: [binary-inventory.tsv](../../reference/binary-inventory.tsv). No binaries are stored in git.
> Replacement status per vendor component - which of these V5 has replaced, and
> what replaces it - is owned by
> [vendor-components.md](../../reference/vendor-components.md), not by this census.

## 1. Counts

| Tier | Rows | Meaning |
|---|---:|---|
| B0 | 34 | 22 boot/modem/coprocessor partitions + 12 WiFi firmware/EEPROM files |
| B1 | 33 | 19 fhdrv kernel modules + 14 vendor WiFi kernel modules |
| B2 | 192 | 81 fhrom binaries + 84 fhrom libraries + 20 Quectel/vendor libraries + 7 modem/userspace binaries |
| B3 | 7 | NVRAM/calibration/config data partitions |
| B4 | 4 | CCCI/DPMAIF/CCMNI/HNAT source inputs |

Total rows: 270. Every ELF row has a byte size and SHA-256 from the live device; B3 rows are listed without hashes until a calibration backup is taken.

## 2. B2 quarantine budget

The B2 budget is **<= 3**, reserved for the modem bootstrap chain:

| Path | Role | Quarantine |
|---|---|---|
| `/usr/bin/ccci_mdinit` | modem boot/power | candidate |
| `/usr/bin/ccci_fsd` | modem file service | candidate |
| `/usr/bin/ccci_rpcd_com` | modem RPC | candidate |

All three were replaced in the boot path - `ccci_mdinit` by `v5mdboot`, `ccci_fsd` by `v5mdfs`,
`ccci_rpcd_com` by `v5rpcd` - so **B2 quarantine is 0**: measured on the box and claimed by
[ADR-0053](../../adr/0053-modem-vendor-exception-ends.md) (2026-12-03). The replacement status
of each component is [vendor-components.md](../../reference/vendor-components.md); this census keeps the V4
baseline's rows as they were.

## 3. Vendor WiFi exception

The 14 vendor WiFi modules include `mt_wifi.ko` (13.5 MB), `mtk_warp.ko`, `mtk_hwifi.ko`, `mt7992.ko`, and related modules. They are B1, not B2. If G2 fails, the only fallback is **one vendor WiFi bundle** treated as a single R1 exception, signed by the Lead, not counted against B2. It is not the default and does not permit a second vendor stack.

## 4. Highest-risk items

| Item | Why it matters | V5 path |
|---|---|---|
| `mt_wifi.ko` + `mt7992.ko` + firmware | WiFi is the second-largest source-control risk | mt76/mt7996e from source; G2 mapping/EEPROM spike |
| `ccci_mdinit` / `ccci_fsd` / `ccci_rpcd_com` | modem may not boot without them | G3; replace or quarantine <= 3 |
| `libqlril.so`, `libqlnet.so`, `libmipc_msg.so` | modem control/data protocol | `v5modemd` + MIPC library |
| `cfgmgr` / `cfg_tool` / `libfhcfg.so` | vendor config tree is a single point of dependency | V5 JSON/TOML config + `v5state` |
| `webs` / `nginx` / `libwebkey.so` | vendor web stack and auth | `v5webd` + source-built UI |
| 19 `fhdrv_*.ko` | vendor kernel API and netfilter hooks | replace with source overlay or remove |

## 5. G0 exit rules

- Every B1/B2 row must have `source` or `quarantine` in the final image; a `tier=B1/B2` row with `quarantine=no` is a build blocker.
- B0 rows must be read-only, hashed, and absent from the public repo.
- B2 quarantine rows must run with least privilege, no network, and an audit trail.
- Vendor WiFi exception, if used, must be one bundle and must appear in the R1 exception list.

## 6. Reproduction

The raw scan was taken read-only over SSH on 2026-11-08. It walked `/fhrom/bin`, `/fhrom/lib`, `/usr/lib` (Quectel patterns), the three ccci daemons, the 14 WiFi modules, and the 12 WiFi firmware files. The raw evidence is outside git:

```text
(local workstation capture)
(local workstation capture)
```
