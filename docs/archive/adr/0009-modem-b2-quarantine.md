# ADR-0009: Shrink P5 to control-plane read-only for alpha.7

Status: **superseded by [ADR-0010](../../adr/0010-attended-vendor-first.md) for the attended vendor-first window; originally accepted 2026-11-09 (Lead-signed P5.8 exception)**.

## Context

The device boot experiment loaded modem firmware through LK but md1 went
0 → 3 → 5 (exception). `ccci_mdinit` logged repeated
`/tmp/nvram_init` misses; no `MD_IMG_EXIST` line was observed.
The 11-file staging set omitted `nvram_daemon`, and the V5 rootfs does
not mount the vendor NVRAM/protect partitions. Prior attempts with mounts and
a file-service keeper still did not reach md1:4.

## Decision

P5 is **SHRUNK TO CONTROL-PLANE READ-ONLY** for alpha.7; cellular data is
unavailable and M5/G3 are not claimed.

B2 arithmetic is explicit: `ccci_mdinit` (required), `ccci_fsd`
(required for the handshakes), `ccci_rpcd_com` (unproven) = 3 candidates.
`nvram_daemon` is an implicit fourth vendor binary. Because B2 ≤ 3
cannot be proven with all required dependencies, the roadmap stop condition
applies: no P6 full-function commitment and no data call.

## Consequences

`libmipc`, query decoders, FSM and identity-redaction guards remain
source-controlled and host-tested. A later window must first resolve NVRAM
readiness, the exact vendor binary set, a reboot to clear sticky md1:5,
captured MIPC wire frames and data-call TLVs. No fake `/tmp/nvram_init`
will be created.
