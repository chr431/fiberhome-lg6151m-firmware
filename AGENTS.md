# AGENTS.md - working rules for this repository

> Front door, not the manual: read this file, then [docs/README.md](docs/README.md).
> Every rule names the document that owns its detail. **Read it to the last
> line** - sections 4 and 5 are what cost boots when they are missed, and a
> memory of an older version is not the file.

> **This file does not grow.** `tools/check/doccheck.py` refuses it past 200
> lines: a section that long belongs in the document that owns the detail, or
> it is two rules wearing one hat.

## 1. What this repository is

`main` builds **V6**: an **OpenWrt-based firmware for the FiberHome LG6151M**
(MediaTek MT6990/T830, MT7992 WiFi, eMMC) combining a pinned OpenWrt base tree,
the declarative `openwrt/` overlay and feed packages, a shared Linux `6.18.44`
kernel, and `src/` platform daemons ([ADR-0060](docs/adr/0060-v6-openwrt-base-and-platform-split.md)).
It runs from either slot ([ADR-0050](docs/adr/0050-dual-v5-ab-slots.md)).

V5 Core (`5.0.1`) is **frozen** on branch `release/5.0` ([ADR-0063](docs/adr/0063-generation-model-by-reference.md));
V4 is retired (2026-12-03, [matrix](docs/archive/reference/V5_PARITY_MATRIX.md) row 72).

## 2. Where the truth lives

| Question | Owner |
|---|---|
| What version is this? | [VERSION](VERSION), [CHANGELOG.md](CHANGELOG.md) |
| Which release artifacts exist? | [VERSIONS.tsv](VERSIONS.tsv) |
| Sources, firmware and toolchain pins | [sources.lock](sources.lock), [firmware.lock](firmware.lock), [toolchain.lock](toolchain.lock), [openwrt/feeds.lock](openwrt/feeds.lock) |
| V6 OpenWrt overlay & prepare/build scripts | [openwrt/README.md](openwrt/README.md) |
| What does the local device hold? | `_local/flash-state.tsv` (local workstation state, untracked; [ADR-0015](docs/adr/0015-image-provenance.md)) |
| What must the system do? | [V6_PARITY_MATRIX.md](docs/reference/V6_PARITY_MATRIX.md) (75 rows) |
| What is where on the case, and what does it do? | [board-io-registry](docs/reference/board-io-registry.md) |
| What is done? | [checklist-state.tsv](docs/reference/checklist-state.tsv) + `make checklist` |
| What is the dated history? | [project-state.md](docs/reference/project-state.md) |
| Which tools exist? | [tools/TOOLS.tsv](tools/TOOLS.tsv) |
| Why was a decision made? | [docs/adr/](docs/adr/) |
| How do I reach the device? | [docs/access.md](docs/access.md) |
| V6 uplink auth contract (`v3`) | [uplink-contract.md](docs/reference/uplink-contract.md) |
| How are tests run, and what may a test assert? | [test-discipline.md](docs/reference/test-discipline.md), [tests/TESTS.tsv](tests/TESTS.tsv) |
| Everything else (board, vendor, components) | [docs/README.md](docs/README.md), the catalog |

Nothing in `_local/` is tracked: source trees, build output, local flash state,
evidence, keys, and secrets.

## 3. Where the project stands

No figures here: a figure in this file goes stale on somebody else's commit.
[project-state.md](docs/reference/project-state.md) owns the version, what
shipped and the dated snapshot; [checklist-state.tsv](docs/reference/checklist-state.tsv)
owns what is done (on a disagreement the checklist wins); `_local/flash-state.tsv`
owns a local workstation's device slot state.

## 4. Invariants

1. **Active rootfs and B0 partitions are read-only ([ADR-0050](docs/adr/0050-dual-v5-ab-slots.md)).**
   The routine write set is the **inactive** slot's pair (`p38`/`p39` from A,
   `p25`/`p26` from B) plus `p1[2060..2069]` via `lg6151m-slot`/`lg6151m-upgrade`;
   a full-disk restore is a disaster exception ([ADR-0003](docs/adr/0003-p39-disaster-restore.md)).
2. **bootctrl only through `/dev/mmcblk0p1`, never the raw device**: offset 2061
   of `/dev/mmcblk0` is GPT. Use [lk_bootctrl.py](tools/devkit/lk_bootctrl.py),
   which refuses to reboot without a matching readback.
3. **A bootctrl write needs the four-fold p26 gate first** (or V6 slot gate via
   `lg6151m-slot`, [ADR-0061](docs/adr/0061-v6-update-chain.md));
   `lg6151m_boot_done` is the boot-time writer that clears a slot's `TRY`, and LK
   counts it ([ADR-0014](docs/adr/0014-boot-success-handshake.md)).
   Never "stabilise" a boot by rewriting flags outside that path.
4. **No credentials, private terms, baked SSH login keys, APNs or MACs in git**:
   secrets and personal keys stay in `_local/` or the environment, and
   [leak_check](tools/check/leak_check.py) + [keycheck](tools/check/keycheck.py)
   gate tracked *and* untracked files. V6 transport, first-boot root password,
   and key-only SSH follow [ADR-0064](docs/adr/0064-v6-security-baseline.md).
5. **No vendor binary, firmware or EEPROM in git** - names, sizes and SHA-256 in
   [firmware.lock](firmware.lock).
6. **No source trees in git** - fetched into `_local/`, pinned by
   [sources.lock](sources.lock) and [openwrt/feeds.lock](openwrt/feeds.lock).
7. **Generation, naming, and boundary gates**: `main` builds V6 only
   ([ADR-0063](docs/adr/0063-generation-model-by-reference.md));
   [no_v5_identifiers](tools/check/no_v5_identifiers.py),
   [v6_boundary_check](tools/check/v6_boundary_check.py),
   [v6_pin_check](tools/check/v6_pin_check.py),
   [v6_single_source_check](tools/check/v6_single_source_check.py), and
   [v6_security_check](tools/check/v6_security_check.py) enforce single-source
   and decoupling rules ([ADR-0062](docs/adr/0062-platform-layer-and-naming.md),
   [ADR-0066](docs/adr/0066-base-tree-pin-and-declarative-overlay.md)).
8. **No device writes from CI.** CI runs `make check` on every pull request and
   on every push to `main`, and never touches a device.
9. **One fact, one place**: one owning file per value or rule; every other
   mention links to it. Duplicated truth is a defect.
10. **Raw evidence stays in `_local/evidence/`, conclusions go to `docs/`**:
   public docs record reproducible commands and sanitized metrics/conclusions,
   never raw dumps or dead links to untracked local evidence folders.

## 5. How work lands, and what it costs

Short branch (`feat/`, `fix/`, `docs/`, `chore/`, `release/`), pull request, no
direct commits to `main`. One concern per PR.
Mid-feature bug interruptions, diagnostic switches, and evidence placement: [dev-loop.md](docs/runbooks/dev-loop.md).

**Four test tiers.** `python3 tools/test/lgt.py` is the loop - it finds the
proving venue by itself, so run it from any shell; `make check` is the gate,
once per branch before a merge. The tiers, the time budget and the ten rules
for what a test may assert are [test-discipline.md](docs/reference/test-discipline.md);
every measured cost figure is [dev-loop.md](docs/runbooks/dev-loop.md) section 1.

**The iteration ladder - climb it in order, and do not skip a rung.** Rungs 3
and 4 are the only writers of `p25`/`p26`, and **an image is built when a change
must live in one, or at the end of a round - never per commit**:

| rung | for | cost |
|---|---|---|
| 1. host tests | anything a host can prove | seconds |
| 2. the box as it stands, artifact on `/data` | behaviour that needs the real box, not a new image | ~1 min |
| 3. **update chain** ([deploy.py](tools/devkit/deploy.py)) | an image-level change: the normal path | ~75 s + audit ([breakdown](docs/runbooks/dev-loop.md)) |
| 4. drill ([drill.md](docs/runbooks/drill.md)) | an exemption: recovery, a p25 change, a box that predates the chain, or the chain itself under test | 9-16 min |

Docs follow [docs/templates/](docs/templates/): no YAML front matter (`doccheck`
refuses `---`), start with `# Title`, UTF-8/LF-only, ASCII paths, English
(localized `README.<lang>.md` exempt), relative links only. Living docs
(`reference/`, `runbooks/`, `architecture.md`) edit in place; immutable records
(`adr/`, `investigations/`, `incidents/`, `releases/`) keep frozen bodies (top
`Amended`/`Superseded` pointer only) or move to `docs/archive/`; `_local/` is
never committed or linked ([charter](docs/charter.md) §3). `CHANGELOG.md` for
what a user notices, `VERSIONS.tsv` only for public release artifacts, an ADR
first for architecture, partition, update or security decisions.

**A version number is a checkpoint, not a counter**: the names are the
charter's ladder ([5.1](docs/charter.md): `alpha.N`, `beta.N`, `rc.N`, then
`x.y.z`), and a plain stage number is only for a confirmed release;
intermediates are `<stage>.<next>.dev.<N>` under `[Unreleased]`, and a dev image
sorts *below* the number it follows - after `beta.1`, `beta.2.dev.1`.

A new tool needs a row in [tools/TOOLS.tsv](tools/TOOLS.tsv) and **one** host test
proving that it refuses (a `tools/check` linter: at most five); a host test
**builds its own venue**, reads no system path and writes nothing in the tree
([dev-loop.md](docs/runbooks/dev-loop.md) section 1 owns the venue rule).

**Edit a file by anchors, never by whole-file rewrite**. When a document and the
device disagree, the device wins: fix the document in the same change.

## 6. Device work

[docs/access.md](docs/access.md) owns the channels (serial console, key-only SSH,
the TCP push), the credentials, the lock and the write boundaries - read it
before the first write. The rules that cost a boot:

- **A hard reboot or power cycle needs a separate, explicit notice to the
  operator**; a soft reboot does not, and a soft reboot is all a flash needs.
- **Do not write a serial, capture or recovery script, including in `_local/`**:
  [tools/devkit/](tools/devkit/) owns the port, the pacing and the gates, and a
  missing capability is an extension of that tool in the same PR
  ([why](tools/devkit/README.md)).
- **Every state-changing operation holds the
  [device lock](tools/devkit/device_lock.py)**; a stale lock is taken over only
  with `--reason`.
- **Session shape**: pre-state, act, verify with hashes (`p25`, `p26` prefix,
  `p39`, bootctrl), local evidence file, release the lock.
  [drill](docs/runbooks/drill.md), [deploy.py](tools/devkit/deploy.py), and
  [stocktrip.py](tools/devkit/stocktrip.py) are that shape as one command.
- **ADB is an available option, not a forbidden one** - off, never a boot or
  recovery path, and enabling it is a security decision
  ([access.md](docs/access.md) section 7). Do not improvise one.
- Recovery: [lk-raw-shell](docs/runbooks/lk-raw-shell.md),
  [recovery](docs/runbooks/recovery.md), [lk-bootctrl](docs/runbooks/lk-bootctrl.md).

## 7. Judgment discipline

**The set being judged must equal the object being judged** - no false positives,
no missed instances. Three failure modes are cheap to repeat:

1. **One instance is not the set**: a role can have several processes.
2. **A substring is not an identity**: `pgrep -f` matches anything that
   *mentions* the name, so compare `argv` tokens exactly.
3. **The observer is inside the observation**: exclude your own pid and your
   ancestors, or judge from a source that does not pass through a command line.

A threshold needs a schedule too: a guard that runs every five minutes cannot
catch a one-minute failure.

**A test asserts behaviour and invariants**: never a file's spelling, never
what is not implemented today, never a wall-clock number in the loop. The
rule and its ten kin: [test-discipline.md](docs/reference/test-discipline.md).

**A replacement is proved, not demonstrated**: one new component at a time
against a proved baseline, with a static contract, a reproduced reference trace
and an in-situ boot that keeps holding
([substitution-protocol](docs/archive/reference/substitution-protocol.md)); the second
replacement may not ride on an unproved first one.

## 8. First 15 minutes

1. Read this file, then [docs/README.md](docs/README.md) and
   [project-state.md](docs/reference/project-state.md).
2. Run `python3 tools/test/lgt.py doctor`, then `python3 tools/test/lgt.py` and
   `make checklist-views`; open `out/checklist/checklist.html`.
3. Read the three ADRs that shape V6: 0060 (OpenWrt base), 0062 (platform split
   and naming), 0063 (generation model).
4. Read the checklist rows for your area first; a row marked `partial` or
   `blocked` already has its reason in the note.
