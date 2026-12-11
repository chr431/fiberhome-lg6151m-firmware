# Security Policy

## Supported versions

| Version | Supported |
|---|---|
| `6.0.0-alpha.1` (V6, in development on `main`) | Not released: no released version to report against |
| `5.0.x` (`release/5.0`) | Security fixes only, through the later of six months after V6 GA and 2027-06-30 |
| `5.0.0-alpha.*` | No (pre-beta development milestones) |
| V4.x | No (retired 2026-12-03) |

`5.0.x` covers every V5 release from `5.0.0-beta.1` onward. **V5 is frozen:**
only three classes of change are accepted on `release/5.0` - a reproducible
defect reported by a user, a CVE rated High or above that affects a shipped
component, and breakage of the build or signing chain that prevents shipping a
security fix. A Critical CVE gets a conclusion within 14 days. The
authoritative copy of the policy - the flow, the forward-port rule and the end
of support - is `docs/reference/v5-maintenance.md` on branch `release/5.0`; it
is not on this branch.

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

Public releases (`5.0.0-beta.1` onward) are signed with the SSH release key `v5-release-2026`, fingerprint `SHA256:gRt7QTx5eg44qE/shuJtma5Q8fgyC4bmGw+eyLV3ZBk`. See [docs/reference/release-signing.md](docs/reference/release-signing.md) and `tools/verify_release.py` for offline verification instructions.
