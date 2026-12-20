# Contributing

Thank you for contributing to `fiberhome-lg6151m-firmware`.

## Workflow and rules

- Read [AGENTS.md](AGENTS.md) and [docs/architecture.md](docs/architecture.md) before opening a pull request.
- Use short-lived branches (`feat/`, `fix/`, `docs/`, `chore/`, `release/`) with one concern per PR and Conventional Commit titles. Direct commits to `main` are not accepted.
- Explain **What**, **Why** (including alternatives rejected for non-trivial design choices), and **Verified** (exact commands/tests run) in the PR / squash commit message. There is no separate ADR directory; irreversible constraints live in [docs/architecture.md](docs/architecture.md).
- Fixes for frozen V5 (`5.0.1`) target `release/5.0` and are limited to the classes in [SECURITY.md](SECURITY.md).
- Before pushing, run `make check` and `make -C src HARDEN=1` on Linux or WSL2 Ubuntu 24.04 (plus C unit tests under ASan/UBSan when touching `src/`).

## Prohibited content

Never commit vendor binaries, firmware/EEPROM blobs, personal credentials, SSH private keys, baked login keys, APNs, MAC addresses, or anything under `_local/`.

## Pull requests from forks

GitHub withholds `LEAK_TERMS` from fork PRs, so CI runs generic and public-structure checks only. Before merging a fork PR, a maintainer runs `make leak` locally with `_local/leak_terms.txt`.

## Inbound licensing

No CLA or DCO is required. Contributions are licensed under the [MIT License](LICENSE), except kernel and mt76 patches under `openwrt/target/mt6990/patches-6.18/` and `openwrt/target/mt76/patches/`, which are licensed under [GPL-2.0](LICENSES/GPL-2.0) as documented in [openwrt/README.md](openwrt/README.md).
