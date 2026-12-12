# ADR-0062: one platform source, a decoupled V5 service plane, and a naming contract

Status: **accepted 2026-12-12**

## Context

[ADR-0060](0060-v6-openwrt-base-and-platform-split.md) named a "shared
hardware/platform layer" and [ADR-0063](0063-generation-model-by-reference.md)
narrowed "shared" to lineage: the platform sources on `main` descend from the
code V5 proved and evolve for V6 only; V5's copy is frozen on `release/5.0`;
after the freeze there is no automatic flow between the refs. What ADR-0063
left to this decision is the layer's membership, how V6 consumes it, and the
names it may carry.

Read on `main` at `a17cd0e` and in the V6 feed on 2026-12-12; the counts below
are measurements, the rest are file readings:

- The platform layer is 12 directories under `src/` - `common`, `libmipc`,
  `v5modem`, `v5modemd`, `v5mdboot`, `v5mdfs`, `v5rpcd`, `v5fan`, `v5pmic`,
  `v5hwmon`, `v5led`, `v5keyd` - plus `patches/kernel`, `patches/wifi`,
  `board/lg6151m` and `configs/boot`. `src/` has 34 directories; the other 22
  are V5 userspace.
- V6 compiles ten of the 34 today: `common`, `libmipc`, `v5fan`, `v5hwmon`,
  `v5mdboot`, `v5mdfs`, `v5modem`, `v5modemd`, `v5pmic` and `v5rpcd`.
  ADR-0060 also names `v5led` and `v5keyd`; the remaining 22 leave with V5.
- The platform layer is 85 tracked files. 76 of their file names contain
  `v5`, and the files hold 2,091 occurrences of a token beginning `v5` or
  `V5` (1,533 lowercase, 558 uppercase). Outside the 12 directories, 230
  files under `tests/unit` and 89 files under `tools/` name a `v5` token; the
  three tool names are `tools/test/v5t.py`, `tools/check/v5check.py` and
  `tools/devkit/v5trip.py`.
- V6 reaches into the V5 tree for four things: `rootfs/usr/sbin/v5slot`,
  `rootfs/usr/sbin/v5wifi-eeprom.sh`, `rootfs/etc/v5/keys/update.pub`, and at
  run time `/data/v5/etc/authorized_keys`. `lg6151m-slot` is V5's `v5slot`
  with five `sed` substitutions in the feed Makefile; `lg6151m-modem` rewrites
  three tokens the same way.

**Ruled by the Lead on 2026-12-12:** no `v5` identifier remains on `main` at
all - paths, file names, directories, symbols, environment variables,
configuration keys, schemas, log tags, service names, tool names and test
names. Two kinds are unavoidable: history and narrative, and a registered V5
interoperation surface, two items today - the V6 slot tool recognising a V5
rootfs by `S98v5boot`, and first boot reading `/data/v5/etc/authorized_keys`,
kept by default because it helps the serial path the install ruling requires.
The rename is in two steps: the platform sources first, before the V6 code
lands, so the V5 tests still on `main` are the regression net; tools and
environment variables after the V5 userspace leaves.

## Decision

1. **The platform layer is the single source, and its membership is a list.**
   The layer is the 12 `src/` directories above, `patches/kernel`,
   `patches/wifi`, `board/lg6151m` and `configs/boot`. It lives on `main`; V5's
   copy on `release/5.0` is a frozen snapshot, not a second maintained copy. A
   change to the layer lands on `main` and is proved there; a V5-only change
   lands on `release/5.0` (ADR-0063 decision 3). The 22 `src/` directories
   outside the list are V5 userspace and leave `main` with the V5 userspace
   removal; until then they stay and their gates stay (ADR-0063 decision 4).
   The layer is not a runtime library shared by two userspaces: it is the same
   code with one owner and one direction of change.

2. **The platform layer does not know the V5 service plane.** A platform
   source may not probe for `netifd`, `procd`, `uci` or `/data/v6` at run time,
   and may not carry a default path into either generation's data or run
   directory. Adaptation is by an environment variable or a compile-time
   selection, as ADR-0060 decided. State and structured log lines go through
   one sink contract. The sink has two backends while `main` still builds V5:
   the V5 backend for that build and the V6 backend (`ubus` and `syslog`) for
   the V6 build, chosen at compile time. When the V5 userspace leaves `main`,
   the V5 backend leaves with it and the V6 backend is the only one. The data
   and run paths are inputs to the daemon; a missing input is a startup error,
   not a fallback to a V5 path. The platform layer does not depend on
   `v5state`, `v5logd`, `v5super`, `v5cfg`, `v5ctl`, `v5netd`, `v5nft` or
   `v5webd`.

3. **V6 consumes only the platform whitelist.** `openwrt/platform-paths.txt`
   lists every platform path the V6 feed may compile or read, in the new
   names; the V6 boundary check refuses a feed that consumes a path outside
   the list. The three build-time reaches into the V5 tree end: V6 owns a
   native `lg6151m-slot`, a native `lg6151m-wifi-eeprom` and its own copy of
   the device update public key, and a feed Makefile may not rename a V5
   script with `sed`. The key's bytes are the kept pair's public half
   (ADR-0061 decision 2); the V6 copy is a file in the V6 feed, not a read
   from a V5 source path. The run-time read of `/data/v5/etc/authorized_keys`
   stays as the registered interoperation surface (decision 4).

4. **The naming contract has two exceptions, and both are registered.** No
   `v5` identifier may remain on `main`. The first exception is history and
   narrative: ADRs, the CHANGELOG, `docs/archive/`, `release/5.0`, git
   history, and V5 used as the previous product's name in prose. The second is
   the V5 interoperation surface, held in one registry,
   `openwrt/interop-surface.tsv`, with a row per item: the item, the V5 string,
   the reader, why the read is necessary, and what happens when the string is
   absent. **Ruled by the Lead on 2026-12-12:** the surface has exactly two
   items today - the V6 slot tool's recognition of a V5 rootfs by
   `S98v5boot`, and first boot's read of `/data/v5/etc/authorized_keys`, kept
   by default. The registry is the only place the naming gate allows a `v5`
   string; a third item is a new decision, not an edit. Two names the current
   V6 snapshot still carries are settled here: the kernel's `-v5` localversion
   is V5's identity and is not carried, and a schema name such as
   `v5.sms.*.v1` is renamed before the handler lands. A schema is an
   identifier, not narrative; it is what a browser and a test resolve.

5. **The rename is two steps, and the first step is the platform layer.**
   The platform rename lands before the V6 code lands, while the V5 tests on
   `main` still exercise the daemons; the V5 tests are the regression net for
   the rename, and V6 code arrives already carrying the new names. The second
   step renames the three tools, the `V5_*` environment variables and the test
   names that remain, after the V5 userspace has left. The measured scale of
   the first step is decision 1's: 12 directories, 85 files, 76 file names,
   about 2,100 occurrences. The rename is a mapping table plus scripted
   substitution and `git mv`, by directory; its acceptance is the build, the
   existing unit tests and a boot audit of each daemon on the device.

6. **The suggested names are proposals; the mapping table is the authority.**
   The names below are the shape the rename is expected to take. A rename
   change may choose another name; what it may not do is keep a `v5` spelling.

   | Object | Now | Proposed |
   |---|---|---|
   | Environment variables and C prefixes | `V5_`, `v5_` | `LG_`, `lg_` |
   | Binaries, packages, services | source name carries `v5`, install name renamed | `lg6151m-*`, source name equal to install name |
   | Test-loop entry | `v5t` | `lgt` |
   | Release and registry gate | `v5check` | `repocheck` |
   | Stock round-trip tool | `v5trip` | `stocktrip`, if a V6 stock return is kept (ADR-0061 does not keep one) |

   `rpcd` keeps a product prefix - `lg6151m-rpcd` - because a bare `rpcd`
   would collide with OpenWrt's own daemon. A package whose source name and
   install name differ is the defect the rename removes, not a convenience it
   keeps.

7. **The gate refuses a breach on every path it manages.** The gate is
   `no_v5_identifiers`. From the platform rename it is strict on `openwrt/`
   and on the platform layer; at the end of the V5 userspace removal it is
   strict on `src/`, `tools/`, `tests/`, `configs/`, the root `Makefile` and
   `.github/`. It judges our own identifiers only: under `patches/` and
   `board/` it judges file names, because a patch body and a DTS are upstream
   text. The interoperation registry is the only allowance, and it is read by
   the gate. Each managed path gets a refusal test: write one `v5` identifier
   back into that path and the gate goes red. The V6 boundary check
   (`v6_boundary_check`) is the second gate: it refuses a platform source that
   probes the V6 service plane at run time and a feed Makefile that renames a
   V5 script.

8. **What the gate does not judge, and why that is not a hole.** The gate does
   not rewrite history: a commit message, an old ADR, a release note or a
   `release/5.0` file may name V5. It does not edit upstream text inside a
   patch or a DTS; it judges those files' names. It does not judge a prose
   sentence that says "V5" as the product. It judges the identifiers a build,
   a test, a service or a tool would resolve - the spellings that would
   otherwise make a V6 reader ask which generation a symbol belongs to.

9. **What enforces this.**
   - The platform rename change lands the mapping table, the `git mv` and the
     substitutions, `openwrt/platform-paths.txt`, the `no_v5_identifiers` gate
     strict on `openwrt/` and the platform layer, and the first refusal test
     for each of those paths. Its acceptance is the build, the existing unit
     tests and the device boot audit.
   - The platform decoupling change lands the sink contract and its V6
     backend, the native `lg6151m-slot`, `lg6151m-wifi-eeprom` and update-key
     files, the `openwrt/interop-surface.tsv` registry, and
     `v6_boundary_check`. Its acceptance is that the platform layer names no
     V5 service-plane symbol and no feed Makefile contains `$(SED)`.
   - The V5 userspace removal's tooling change lands the second rename and
     makes `no_v5_identifiers` strict on `src/`, `tools/`, `tests/`,
     `configs/`, the root `Makefile` and `.github/`, with one refusal test per
     path. Until that change, the gate is not strict there, and this ADR says
     so rather than claiming a coverage it does not have.

## Consequences

- **One layer, one direction.** A platform fix has one home and one proof;
  V5's copy is the snapshot its release tag names. Nobody has to ask whether a
  platform change must also land on `release/5.0`, because the answer is no
  (ADR-0063).
- **V6 stops borrowing V5's files.** The slot tool, the EEPROM script and the
  update key become V6 files with V6 names; the `sed` renames and the
  `$(V5_REPO_ROOT)` reads go. A V6 reader can tell what the feed consumes from
  one list.
- **The platform layer stops being a V5 program that happens to compile on
  V6.** It publishes through one sink, takes its paths as inputs and does not
  probe the service plane. The cost is a small interface to maintain; the
  benefit is that the same source can be built for either generation without a
  runtime guess.
- **The rename is large and is paid once.** 12 directories, 85 files, 76 file
  names and about 2,100 occurrences in the layer, plus the tests and tools
  that name it. Doing the platform half first means the V5 tests still on
  `main` are the net; doing the tool half later means the V5 userspace's own
  names leave with it.
- **The exceptions are visible.** Two strings, two readers, one registry.
  A reader who sees `S98v5boot` or `/data/v5` in V6 code finds the row that
  says why, instead of a convention that lives in a reviewer's memory.
- **What is given up.** A single `main` no longer carries both generations'
  userspace (ADR-0063 already accepted that), and the rename is a large diff
  with no behaviour change. A platform change that V5 would also want is not
  carried to `release/5.0`; it is V6's or it is V5's, never both.

## Alternatives

- **Keep the `v5` names and document that they are historical.** Rejected by
  the Lead's ruling: a name is what a reader and a tool resolve, and a `v5`
  symbol in a V6 daemon makes every future reader ask which generation owns
  it. The two registered strings are the only names that must stay, and they
  are registered precisely because they are read by V6.
- **Rename everything in one change, after the V6 code lands.** Rejected: the
  V5 tests on `main` are the only regression net the platform daemons have,
  and a rename after the V6 code lands would have to prove both the rename and
  the new code at once.
- **Keep a V5-compatibility build switch in the platform layer.** Rejected by
  ADR-0063 decision 3: a switch is a second configuration, and every gate and
  build would have to run twice to mean anything. The layer evolves for V6;
  V5's copy is frozen.
- **Let V6 keep reading `v5slot`, `v5wifi-eeprom.sh` and `update.pub` from the
  V5 tree.** Rejected: those reads make the V6 build depend on a tree that
  `main` is removing, and a `sed` rename is a second source of truth for a
  script's content. The native files and the whitelist replace them.
