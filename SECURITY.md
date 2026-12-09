# Security Policy

## Supported versions

| Version | Supported |
|---|---|
| `5.0.0-beta.1` and later | Yes |
| `5.0.0-alpha.*` | No (pre-beta development milestones) |
| V4.x | No (retired 2026-12-03) |

## Reporting a vulnerability

Please **do not** open a public GitHub issue for suspected security vulnerabilities.

Report vulnerabilities privately through **GitHub Security Advisories** (**Security -> Advisories -> Report a vulnerability** on this repository). Include:

- Affected component, version, or commit SHA;
- Reproduction steps or proof of concept;
- Impact assessment (e.g., WAN exposure, auth bypass, privilege escalation, or OTA verification bypass).

## Scope

- **In scope**: V5 userspace services (`src/`), web UI (`v5webd`), OTA update verification (`v5update`), build/release tooling (`tools/`), and kernel/board configuration (`board/`, `configs/`, `patches/`).
- **Out of scope**: Vendor B0 firmware/bootloader/modem binaries (`firmware.lock`) and stock FiberHome images.

## Verifying releases

Public releases (`5.0.0-beta.1` onward) are signed with the SSH release key `v5-release-2026`, fingerprint `SHA256:Wc/lFzU43zafPnmHkMtYc1Fo3CB09Xj4Bu7F6bahCbA`. See [docs/reference/release-signing.md](docs/reference/release-signing.md) and `tools/verify_release.py` for offline verification instructions.
