# Contributing

Thank you for contributing to `fiberhome-lg6151m-firmware`.

## Workflow and rules

- Read [AGENTS.md](AGENTS.md) and [docs/charter.md](docs/charter.md) before opening a pull request.
- Work on short-lived branches (`feat/`, `fix/`, `docs/`, `chore/`, `release/`) with one concern per pull request; direct commits to `main` are not accepted.
- Feature pull requests target `main`. A fix for V5 targets `release/5.0`: that line is frozen and accepts only the three classes in [SECURITY.md](SECURITY.md), under the policy in `docs/reference/v5-maintenance.md` on branch `release/5.0`.
- Run `make check` locally (Linux or WSL2 Ubuntu 24.04) before pushing. Every pull request must pass all CI gates (`doccheck`, `linkcheck`, `v5check`, `leak_check`, `keycheck`, `cvecheck`, `unit`, and `contracts` where applicable).
- Architecture, partition, update, or security changes require an ADR under `docs/adr/` first.

## Prohibited content

Never commit vendor binaries, firmware/EEPROM blobs, personal credentials, SSH private keys, baked login keys, APNs, MAC addresses, or anything under `_local/` (`leak_check` and `keycheck` fail closed on both tracked and untracked files).

## Pull requests from forks

A pull request from a fork does not get the private-term scan: `LEAK_TERMS` is a repository secret, GitHub does not pass secrets to a run triggered by a fork's pull request, and CI therefore scans with the generic and public-structure checks only. Before merging one, the maintainer runs the leak gate locally with the private terms file in place - `make leak`, which reads `_local/leak_terms.txt` and scans the history as well as the worktree.

## Inbound licensing

This project does not require a CLA or DCO. By submitting a pull request, you agree that your contribution is licensed under the repository's [MIT License](LICENSE), except changes to `patches/`, which are licensed under [GPL-2.0](LICENSES/GPL-2.0) as documented in [patches/README.md](patches/README.md) (see [docs/reference/legal-review.md](docs/reference/legal-review.md), decision D4).
