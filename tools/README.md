# Tools

`TOOLS.tsv` is the single registry for all runnable tools (`active`, `experimental`, `archived`), enforced bidirectionally by `tools/check/toollint.py`.

## Rules

- **Schema (8 columns)**: `name`, `path`, `purpose`, `status`, `entrypoint`, `test`, `consumer`, `notes`.
- **Directory-bound status**:
  - `active`: lives outside `tools/experimental/` and `tools/archive/`, has non-empty `entrypoint`, `test`, and `consumer`, and `.py` tools expose `--help` / `ArgumentParser`.
  - `experimental`: lives under `tools/experimental/`, carries `issue=` and `expiry=YYYY-MM-DD` (`<= 60` days, not expired) in `notes`, and is never called by production scripts.
  - `archived`: lives under `tools/archive/` (read-only historical scripts).
- **Internal shared libraries**: non-CLI helper modules under `tools/` use a leading `_` (such as `tools/check/_common.py`) or appear in `LIB_MODULES` in `tools/check/toollint.py`; they are not registered in `TOOLS.tsv`.
- **Host shell discipline**: host executable shell scripts under `tools/` and `tests/` (excluding `tools/archive/` and explicitly listed sourced/exempt files) must be LF-only, `shellcheck -S error` clean, and declare `set -eu` within the first 15 non-comment lines.
- **CI boundary**: CI runs read-only checks and host unit tests only; never device-writing tools.

## Directories

| Directory | Purpose |
|---|---|
| `check/` | `docindex`, `doccheck`, `linkcheck`, `toollint`, `v5check`, `leak_check`, `hygiene`, etc. |
| `build/` | build, package, sign, SBOM, release |
| `devkit/` | lab device deploy, serial recovery, round-trip, and soak utilities |
| `test/` | test runner front door (`v5t.py`), venue setup, service probing |
| `checklist/` | capability checklist validation and view generation |
| `experimental/` | time-boxed experiments (`issue=` + `expiry=`, `<= 60` days) |
| `archive/` | historical tools, read-only |
