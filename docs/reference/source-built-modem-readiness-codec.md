# Source-built modem readiness and data-call codec

**Conclusion:** V5 now tracks host-testable, fail-closed source building blocks for the observed NVRAM/CCCI readiness contract and the statically recovered MIPC data-call schema. These modules do not boot a modem, write a device marker, open a MIPC channel, send a data-call request, or claim `md1:4` / a live data call.

## Scope and authority

- Source-controlled only: original MIT-commented C under `src/lg6151m-modemd/` and `src/libmipc/`, host C vectors under `tests/unit/c/`, and Python wrappers under `tests/unit/`.
- No vendor headers, binaries, firmware, EEPROM, raw logs, credentials, APN values or SIM identity enter git. Test values are neutral bytes generated in memory.
- ADR-0012 is the decision boundary; the attended source-first findings document retains the original evidence conclusions. This document records implementation status, exact static limits and test-only build integration.

## V5-owned readiness contract

The observed vendor consumer reads a one-byte ASCII `1` marker from `/tmp/nvram_init`. The V5 library represents that contract as a decision plus an explicit emitter; it has no fixed path and performs no write by default.

The pure decision function accepts a readiness evidence structure with these gates:

1. real NVRAM data-view presence;
2. real protect data-view presence;
3. CCCI device presence;
4. image-existence evidence;
5. `ccci_rpcd_com` readiness;
6. an available, parsed `md1` state, with the observed exception state 5 refused.

Every absent/false gate fails closed with a distinct reason. The CLI default is read-only. A marker can be written only when the caller supplies both `--emit-marker PATH` and `--allow-write`, and the emitter re-evaluates all gates immediately before writing exactly one byte to the caller-selected path. Host tests use temporary caller-selected paths, never the fixed `/tmp` marker path.

This is not readiness fabrication: the shim does not collect evidence, issue ioctls, start daemons, mount views, claim `md1:4`, or infer success from the marker itself.

## Statically observed CCCI ioctls

| Value | Static role | Order/limit |
|---|---|---|
| `0x4004431d` | `SET_MD_IMG_EXIST` candidate / image-existence signal | issued before the observed NVRAM marker gate |
| `0x430d` | trigger candidate | issued after the observed NVRAM marker gate |
| `0x80044301` | state poll | observed poll value; exact argument/return semantics remain unverified |

These values are recorded as static observations only. The V5 modules do not call `ioctl`, perform a device write, or reproduce the vendor boot sequence. Absence of a matching log string is not proof that an ioctl was absent.

## MIPC data-call codec status

The 16-byte little-endian MIPC header and 8-byte-aligned TLV record rule come from the existing `mipc.h` frame helpers: `record_size = (4 + len + 7) & ~7`.

- Request msgid: `0x0201`.
- Response msgid: `0x0202`, inferred only by the observed response = request + 1 convention.
- Request TLVs: `0x0102` apn_type u32; `0x0103` ip_type u8 (1 IPv4, 2 IPv6, 3 IPv4v6); `0x0104` roaming_type u8; `0x0105` auth_type u8; `0x0101` apn string max 100; `0x8106` username string max 64; `0x8107` auth_value string max 64; `0x0108` ipv4v6_fallback u8; `0x0109` bearer_bitmask u32.
- Builders reject null/missing/oversized values, invalid IP type and insufficient output buffers. They do not log value bytes, open a channel, or dial automatically.

Response parsing is deliberately conservative:

- `0x0100` is a data-call-specific u8 result. It is separate from the legacy/common generic result tag `0x0000` used by `mipc_tlv_result()`.
- `0x0102` is exposed as `cid_or_identifier`, not as a proven CID semantic.
- `0x0125` is a u32 interface-id getter; `0xff` is a no-interface-id sentinel. A non-sentinel value derives `ccmni%u` as `ifname`. This is an inference from the observed formatting rule, not a runtime claim.
- Statically observed response tags include `0x0100`, `0x0101`, `0x0102`, `0x0103`, `0x0108`, `0x010d`, `0x0112`, `0x0123`, `0x0124`, and `0x0125`. The codec preserves strict generic TLV views for observed records.
- Exact mapping for `result`-adjacent fields beyond the conservative getters, `cid`, all IPv4/IPv6 address, mask, gateway, DNS and MTU fields, and CLAT fields is NOT fully proven. The parser sets `address_fields_unknown` and does not invent tag-to-field mappings.

The parser rejects empty or non-8-aligned payloads, truncated or overlong TLV records, nonzero padding, duplicate tags, missing data-call result, wrong scalar widths, wrong response msgid, and malformed frames. All C vectors are synthetic/redacted and keep `leak_check` zero-hit.

## Build integration and acceptance

Device image and alpha.7 build scripts are unchanged. New sources are compiled once through the dedicated `tests/unit/c/run_source_built_modem_tests.sh` test-only path with `-std=c11 -Wall -Wextra -Werror`, invoked by one Python unittest wrapper. The existing `run_libmipc_tests.sh` runner keeps its original scope. The CLI is compiled by the dedicated host path and its read-only default is asserted. No executable artifact is tracked.

Host tests cover all-pass and each readiness gate failure, refusal to auto-write, gated one-byte emission, pure decision behavior, request TLV order/value encoding, request rejections, frame wrapping, response safe-field parsing, malformed/duplicate/truncated vectors, sentinel handling, and generic strict iteration.

## Explicit non-claims

No `md1:4` state, data-call runtime capture, live MIPC transaction, active data session, B1/B2 closure, SC-1..SC-6, parity milestone, M4/M5/M6, release artifact or runtime acceptance is claimed. Live use requires a later attended runtime capture and a separate acceptance record.
