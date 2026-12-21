# AGENTS.md - working rules for this repository

> Front door, not the manual. Keep this file focused on invariants, truth
> ownership, and commands; living details live in [docs/README.md](docs/README.md).

## 1. What this repository is

`main` builds **V6**: an **OpenWrt-based firmware for the FiberHome LG6151M**
(MediaTek MT6990/T830, MT7992 WiFi, eMMC) combining a pinned OpenWrt base tree,
the declarative `openwrt/` overlay and feed packages, Linux `6.18.68`, and `src/`
platform daemons ([docs/architecture.md](docs/architecture.md)).

V5 Core (`5.0.1`) is **frozen** on branch `release/5.0`. Historical ADRs,
investigations, and incidents are preserved at tag `archive/pre-v6-cleanup-20261220`.

## 2. Where the truth lives

| Question | Owner |
|---|---|
| Architecture & non-negotiable trade-offs | [docs/architecture.md](docs/architecture.md) |
| Hardware / SoC / kernel errata | [docs/hardware/mt6990-errata.md](docs/hardware/mt6990-errata.md) |
| Device access, serial/SSH channels, lock | [docs/access.md](docs/access.md) |
| Version & user-visible changes | [VERSION](VERSION), [CHANGELOG.md](CHANGELOG.md), [VERSIONS.tsv](VERSIONS.tsv) |
| Source, firmware & toolchain pins | [sources.lock](sources.lock), [firmware.lock](firmware.lock), [toolchain.lock](toolchain.lock), [openwrt/feeds.lock](openwrt/feeds.lock) |
| OpenWrt overlay & prepare/build scripts | [openwrt/README.md](openwrt/README.md) |
| Capabilities & live checklist | [docs/reference/V6_PARITY_MATRIX.md](docs/reference/V6_PARITY_MATRIX.md), [docs/reference/checklist-state.tsv](docs/reference/checklist-state.tsv) |
| Case I/O, buttons, LEDs | [docs/reference/board-io-registry.md](docs/reference/board-io-registry.md) |
| Uplink auth contract (`v3`) | [docs/reference/uplink-contract.md](docs/reference/uplink-contract.md) |
| Local device state, secrets, evidence | `_local/` (never tracked; [docs/reference/local-layout.md](docs/reference/local-layout.md)) |

## 3. Non-negotiable invariants

1. **Active rootfs and B0 partitions are read-only.** Routine writes target
   only the inactive slot (`p38`/`p39` from A, `p25`/`p26` from B) plus
   `p1[2060..2069]` via `lg6151m-slot`/`lg6151m-upgrade`.
2. **`bootctrl` only through `/dev/mmcblk0p1`, never `/dev/mmcblk0`.** Offset
   2061 of the raw device is GPT. Use [lk_bootctrl.py](tools/devkit/lk_bootctrl.py)
   with readback verification and the inactive-slot rootfs gate.
3. **`lg6151m_boot_done` is the boot-time writer clearing `TRY`.** Never bypass
   that handshake to "stabilize" a boot.
4. **Zero secrets, credentials, private terms, baked SSH keys, APNs, or MACs in
   git.** `leak_check` and `keycheck` enforce tracked and untracked files.
5. **No vendor binaries, firmware, EEPROM, or external source trees in git.**
   Pin hashes in `firmware.lock`, `sources.lock`, and `openwrt/feeds.lock`.
6. **No device writes from CI.** Every state-changing local device op holds
   [device_lock.py](tools/devkit/device_lock.py). Hard power cycles require
   explicit operator notice. Use [tools/devkit/](tools/devkit/) instead of
   ad-hoc serial scripts.
7. **Living docs only.** `docs/` holds current state, hardware errata, and
   runbooks. Investigations and postmortems go to GitHub Issues or
   `_local/evidence/`; architectural *Why* goes in squash commit messages (or
   [docs/architecture.md](docs/architecture.md) for irreversible constraints).

## 4. Workflow and verification

- Short branches (`feat/`, `fix/`, `docs/`, `chore/`, `release/`), linear
  squash merges, Conventional Commit PR titles (`What / Why / Verified`).
- **Iteration ladder**: (1) host tests -> (2) live `/data` artifact ->
  (3) update chain ([deploy.py](tools/devkit/deploy.py)) ->
  (4) serial drill ([docs/runbooks/drill.md](docs/runbooks/drill.md)).
- **Key commands**:
  - `make check` — full CI gate (`doccheck`, `linkcheck`, V6 policy, security/leak/key/CVE, unit tests)
  - `make -C src HARDEN=1` — build and link all 8 V6 C daemons with PIE/RELRO/canary/FORTIFY
  - `python3 tools/test/lgt.py` — host test loop (auto-mirrors to WSL ext4 from Windows)
  - `make v6-prepare` / `make v6-build` / `make v6-audit IMG=...`
  - `make deploy ROOTFS=...` / `make drill`
- Standard quality configs: [pyproject.toml](pyproject.toml) (`ruff`, `mypy`, `pytest`)
  and [.clang-format](.clang-format). C unit tests run under ASan+UBSan in CI.
- Docs: UTF-8 without BOM, LF-only, ASCII paths, no YAML front matter, relative
  links only, never link `_local/`.
