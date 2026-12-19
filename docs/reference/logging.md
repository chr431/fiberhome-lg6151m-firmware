# Retired pre-V6 log-plane contract

> This filename was a living V5 document on `main`. Its full text is preserved in git history and on `release/5.0`; its V5 sockets, schemas and daemons are not provided by V6.

V6 platform daemons emit structured records through the `lg_sink` contract ([lg_sink.h](../../src/common/lg_sink.h)): syslog and atomic state snapshots under the caller-supplied run directory, with no legacy path fallback. See [architecture.md](../architecture.md), [ADR-0062](../adr/0062-platform-layer-and-naming.md) and [ADR-0064](../adr/0064-v6-security-baseline.md).
