# The dev loop: climb the ladder, and pay for an image only when you must

## Scope

This runbook owns the **iteration ladder** - which changes are proved on the
host, which on the running box without a new image, which through the update
chain, and which need the drill - with the **cost of each rung**, because the
round's time is spent there. It also owns the rule that decides when an image is
built at all, plus the rules for mid-development bug interruptions, temporary
diagnostic kernel switches, and where investigation artifacts land. Rung 2's
recipe is below; the chain's own operator flow is
update.md; the drill is [drill.md](drill.md), and since
2026-11-20 it is an exemption rather than the loop.

## The ladder

| rung | what runs | for | measured cost |
|---|---|---|---|
| 1. host | `python3 tools/test/lgt.py` while iterating ([lgt](../../tools/test/lgt.py)), `make check` before a merge | anything a host can prove: pure logic, parsers, plans, contracts | the loop's budget, then ~2 min |
| 2. dev loop | the box as it stands, plus the candidate artifact on `/data`, started by hand | behaviour that needs the real box but not a new image: one daemon's logic, a runtime config it re-reads | ~1 min |
| 3. update chain | [`deploy.py`](../../tools/devkit/deploy.py): signed `v5.update.v2` bundle, push, `v5update apply` (writes inactive slot + 1 soft reboot), [`boot_audit.py`](../../tools/devkit/boot_audit.py), `v5update commit` | an image-level change - **the normal path** (symmetric A/B default since `alpha.42`, ADR-0050) | **~75 s** symmetric A/B OTA (was 2m43 legacy v1, breakdown) |
| 4. drill | [`make drill`](drill.md) / [`lk_flash.py`](../../tools/devkit/lk_flash.py) - drives LK on the serial console | disaster exemption: neither slot boots, bootstrapping pre-chain images, or testing LK recovery itself (`lk_flash` supports `p25/p26` and `p38/p39`) | 9-16 min |

**Climb in order, and do not skip a rung.** The escalation rule is
one-variable-shaped on purpose, per the
substitution protocol: rung 2 proves a
candidate *in situ*, rung 3 proves it *in an image*, and a rung-3 pass is what
promotes the change. Some defects only exist at rung 3 - the roster capacity and
rcS-ordering classes are invisible to a manual restart - which is why rung 2
never *replaces* rung 3; it only stops rung 3 from being paid five times a night.

**When an image is built at all.** A change that does not have to live in the
rootfs does not get one: rung 2 first, and a round's image at its end (or when
the change is in the boot path). Two deploys in one round means the first one
should have been a rung-2 session.

**There is no deploy budget** (2026-11-23, Lead decision). The ceiling of two
image deploys a day that audit R7 added on 2026-11-21 is withdrawn: a day
spent on one hard fault can legitimately need several images - a wedge round
ships its fix, and the first boot of that fix shows what only a boot can
show. `deploy.py` no longer counts the day's deploys. What still bounds an
image is the paragraph above: a change that rung 2 can prove is proved there
first.

## What a rung costs, and what the gates can see

| operation | measured | notes |
|---|---|---|
| `lgt` (the loop) | ~18–25 s | the loop gates and pytest (`-n auto --dist loadfile -m "not gate and not nightly"`), side by side. Per-module markers live in each test file (`docs`, `gate`, `nightly`, `needs(...)`); `tests/conftest.py` enforces anti-silent-skip |
| `make check` | ~58 s | the gate: both gate lists and every module of tier `loop` and `gate` (the modules in 47 s). CI runs it on every pull request that is not docs-only and on every push to `main`; the contracts are their own job |
| `lgt contracts` | ~66 s | the scenarios that wait for real seconds - a key held four, a respawn within five, a slow applier served beside, a child that will not die - each measurement printed on a `MEASURE` line against its contract |
| `compile_check` | 7.3 s on 2026-12-05 (3.5 s on 2026-11-28, with 86 files; 107 now) | in the venue, a Linux filesystem, compiling every `src/**/*.c` on the host cc. On the 9p mount the same gate had not finished after five minutes, which is why `lgt` mirrors the tree first; and the headers outside `src/` - the OpenSSL sysroot's, and the plugin host's Lua (ADR-0054) - are read from a copy beside the venue, because on the mount each one cost every include of every file a round trip (26.6 s on 2026-12-05, before Lua's copy). Warnings are shown, not fatal, because host gcc and the pinned cross gcc do not warn identically; the image's own `-Werror` build stays in `build_services.sh`, and the only exemption is the out-of-tree kernel module, named with its reason |
| `deploy.py` (symmetric A/B default) | **~75 s** + audit; **2m26** for the whole chain with the bundle built and pushed | single soft reboot (`v5.update.v2`, inactive slot write + `v5trial` commit; `--host 169.254.9.1` also supported over `usb0`). The 2m26 is bundle create + push + apply + reboot + audit + commit on `alpha.42.dev.7`, 2026-12-02 (55.9 MB bundle, audit ok at 62.1 s; (local workstation capture)) |
| `deploy.py --legacy-v1` (`--bar down`) | **2m43** | legacy two-phase `v5.update.v1` (`boot-update.img`, two reboots; measured 2026-11-20 on `alpha.35.dev.8`/`.dev.10`, breakdown) |
| `drill.py` | 9-16 min | 42 s stage + 228 s LK flash + 49 s boot + the accept window |

**A host test builds its own venue.** It creates its paths under `mkdtemp`,
never reads or creates a system path, and leaves nothing behind in the tree:
`/mnt/vendor` is the device's, not the suite's. Measured cost of ignoring
this, 2026-11-15: a suite created `/mnt/vendor` itself and served whatever
the host happened to hold, so CI reported 239 checks and one failure where
this workstation reported 261 and none - and the failing assertion was a
*daemon* rule that had not changed. **One venue is a proof** - Linux, on a
Linux filesystem, with the Python `toolchain.lock` pins - and `lgt` finds it
from any shell, mirroring a tree that sits on a 9p mount. What the venue
cannot provide is declared per module (`pytest.mark.needs(...)` validated by
`tests/conftest.py`), and a skip without such a need is
a red run. Windows-native Python is not a venue: its reds are not chased.

## Procedure (rung 2 - measured 2026-11-19, candidate v5fw)

1. **Hold the device lock** for the session
   ([device_lock](../../tools/devkit/device_lock.py)), as for any
   state-changing work; a hand-started daemon is state.
2. **Push the candidate under the dev prefix** - `/data/v5/dev/` and nowhere
   else - with [push.py](../../tools/devkit/push.py) (key-only SSH, hashes both
   ends; `--mode` sets the exec bit, and a file that arrives without one is
   `chmod +x`ed by hand: measured `nohup /data/v5/dev/v5fw` -> `Permission
   denied` until chmod). The `nc`/port-80 path devput used is gone: since
   ADR-0029 the GUI's redirect owns 80, and push.py is the bulk transport.
3. **`v5ctl stop NAME`**, then start the candidate backgrounded
   (`nohup /data/v5/dev/<name> > /data/v5/dev/<name>.log 2>&1 &`) with the
   manifest's argv. Two measured truths shape this step:
   - **The stop does not hold.** The row's restart verb asks the supervisor
     for the service back within the row's dwell (~90 s measured for `v5fw`),
     so the candidate ends up running *beside* a respawned manifest instance.
   - **The roster judges identity, not behavior.** `service.v5fw` reads
     `ok (matches=1)` counting only the exact-argv `/usr/sbin/v5fw` instance;
     the `/data` candidate is invisible to its row. Judge the candidate by
     what it publishes - `fw.ruleset ok (fw.ruleset_ok=1)` held throughout the
     measured session, published by the candidate itself.
4. **Iterate.** Rerun steps 2-3 per candidate; nothing on p25/p26 changed, so
   a reboot at any time drops the box back to its image - the dev state is
   gone, by design.
5. **Restore before ending the session**: kill the candidate, `v5ctl start
   NAME` if the manifest instance is not already back (the restart verb
   usually brought it), verify the row reads `ok` again, remove the prefix
   (`rm -rf /data/v5/dev`), and record in the session's evidence what ran and
   for how long.

**Coexistence is the rung's boundary condition.** Running beside the manifest
instance is safe only for idempotent services (v5fw: measured good - two
instances both poll `v5nft status` and apply the same ruleset harmlessly). A
candidate that binds a socket or claims an exclusive resource cannot coexist
- the same session measured the counterexample, a second dnsmasq failing
`Address in use` - and is rung-3 material by definition: build an image and
drill it. And never run an unexamined daemon bare on the box to "see what it
does": a bare `v5super` is a second supervisor, the exact restart-storm hazard
rootfs's inittab documents from 2026-11-13. Read the interface on the host
(`v5ctl` owns the supervisor conversation); the supervisor's own recovery path
is init's `::respawn` line - kill it and init rebuilds the whole set.

## Hygiene rules

- **The dev prefix is the whole inventory.** Everything a dev loop puts on the
  box lives under `/data/v5/dev/` - cleanup is one command, and the drill's
  preflight records whether the prefix exists, so a report that says
  `DEVDIR=present` is a box whose running state may not be its image.
- **flash-state still tells the truth.** It records what each slot (`p25`/`p26`, `p38`/`p39`) holds, not what temporary binary is running from `/data`; a dev-loop session does not touch it.
- **No manual partition writes, ever** (AGENTS.md 4); promoting the change is
  exactly what rung 3 (`deploy.py`) is for. Only the inactive slot is ever
  written during normal updates; the active rootfs and B0 partitions stay read-only.
- **The kernel root is bounded.** A generation's tree and build directories -
  20 to 24 GB a generation - stay on the host for the generation on the box and
  one in progress, nothing older: `prepare` removes the rest, and
  `python3 tools/build/kernel_generation.py prune` shows what would go. The rule
  and what it never touches:
  kernel-build-governance.md section 4.6.
- **Evidence as usual**: `_local/evidence/<date>-devloop-<topic>/`, with the
  candidate's hash and the facts that judged it.

### Operating intentional flight mode (`lg6151m-modemd flight-mode`)

By default, `lg6151m-modemd` treats an unexpected `AT+CFUN=0` as a fault and
recovers to `AT+CFUN=1` after the 12 s settle window. To keep the modem
intentionally in flight mode without triggering automatic recovery:

- **Temporary (until reboot)**: `lg6151m-modemd flight-mode on` creates
  `/run/lg6151m/flight-mode`. Clear with `lg6151m-modemd flight-mode off`.
- **Persistent (across reboot)**: `lg6151m-modemd flight-mode on --persist`
  creates `/etc/lg6151m/flight-mode`. Clear with
  `lg6151m-modemd flight-mode off --persist`.
- **Inspect**: `lg6151m-modemd flight-mode status` prints
  `flight-mode=<on|off> run=<0|1> persist=<0|1>`.
- When `off` is run without `--persist` while `/etc/lg6151m/flight-mode` is
  present, the command leaves the persistent flag intact and warns on stderr.
- For isolated host testing, `LG_FLIGHT_FLAG` and `LG_PERSIST_FLIGHT_FLAG`
  override the runtime and persistent flag paths.

## Mid-development bug investigations, diagnostic switches, and evidence

### Diagnostic switches (ADR-0065 single field profile)

- **Always-on low-overhead "black box" switches in `main`**: `CONFIG_PSTORE_RAM=y`
  (`ramoops`), `CONFIG_SLUB_DEBUG=y` (mechanism compiled in without default-on
  overhead; never `SLUB_DEBUG_ON`), `CONFIG_BUG_ON_DATA_CORRUPTION=y`,
  `CONFIG_STACKPROTECTOR_STRONG=y`, `CONFIG_FORTIFY_SOURCE=y`, and
  `CONFIG_DEBUG_INFO=y` (symbols kept in host `vmlinux` for `addr2line`, not
  shipped in the firmware image).
- **Heavy diagnostic switches never land in `main`**: `CONFIG_KASAN=y`,
  `CONFIG_SLUB_DEBUG_ON=y`, `CONFIG_DEBUG_VM=y`, `CONFIG_DMA_API_DEBUG=y`,
  `CONFIG_PAGE_OWNER=y`, and one-off probe modules (`diag_probe.ko`,
  `soc_probe.ko`) must **never** be committed to `main` or added to
  `openwrt/target/config-6.18-*.fragment`. Apply them strictly via
  `openwrt/scripts/v6_build_fast.sh --diag-fragment <_local/work/...>`.
- **Temporary diagnostic kernel guard patches carry an exit criterion**:
  temporary instrumentation patches (such as `mm/` guards) must declare an
  explicit removal criterion (for example, a clean soak window after the
  root-cause fix lands) so they do not linger permanently in `openwrt/target/mt6990/patches-6.18/`.

### Handling a mid-feature bug interruption

1. **Freeze the feature branch; branch the bug fix in an isolated worktree.**
   Keep the in-progress feature worktree untouched and create a separate
   `git worktree` under `_local/work/wt-<topic>` from `origin/main` on
   `fix/<topic>` (create the worktree from WSL when running WSL `make check`,
   since Windows-created worktree `.git` paths break WSL `git log`).
2. **Isolate probes and device tests.** Place temporary scripts,
   `--diag-fragment` files, and probe sources under
   `_local/work/<YYYY-MM-DD>-<topic>/`. Keep Slot A on committed stable `main`
   and flash diagnostic builds to the inactive slot via
   `deploy.py --no-commit` (trial); revert to Slot A when done and commit only
   after the root-cause fix is verified.
3. **Reset OpenWrt `.config` after any diagnostic build.** After using
   `--diag-fragment` or editing `$OWRT_DIR/.config`, restore `$OWRT_DIR/.config`
   from `openwrt/configs/lg6151m-v6.defconfig` before returning to normal builds.
   `tools/build/v6_kernel_config.py` (`STALE_DIAG_KERNEL_SYMS`) enforces this
   fail-closed by refusing leftover `CONFIG_KERNEL_KASAN=y`,
   `CONFIG_KERNEL_DEBUG_VM=y`, `CONFIG_KERNEL_SLUB_DEBUG_ON=y`, or
   `CONFIG_KERNEL_DMA_API_DEBUG=y` when `--diag-fragment` is omitted; if
   vermagic changed, rebuild affected kernel packages (`mac80211`, `mt76`).
4. **Assign kernel patches to their `9800..9999` domain slot; one concern per PR.**
   `v6_single_source_check` and `test_kernel_patches` enforce unique 4-digit
   `9800..9999` prefixes with no letter suffixes (gaps are allowed), plus
   `From:`, `Subject:`, and `Upstream-Status:` headers across both
   `openwrt/target/mt6990/patches-6.18/` and `openwrt/target/mt76/patches/`.
5. **Run the CI-equivalent gate locally before pushing.** Run
   `LG_BUDGET=report LEAK_REQUIRE_TERMS=1 make check` in WSL before
   opening or updating a PR.

### Where evidence and conclusions live

| Artifact | Location | Tracked | Closure rule |
|---|---|---|---|
| Raw captures, `ramoops`, register dumps, one-off probe sources | `_local/evidence/<YYYY-MM-DD>-<topic>/` | No | Cite only as `(local workstation capture)` in public docs; never link `_local/`. |
| Temporary build scripts, `--diag-fragment` files, interruption worktrees | `_local/work/<YYYY-MM-DD>-<topic>/` or `_local/work/wt-<topic>/` | No | Delete on closure so the workspace stays clean. |
| Permanent hardware/SoC/modem conclusions | `docs/hardware/mt6990-errata.md` | Yes | Distill verified facts once root cause is locked. |
| Incident timelines & investigation notes | GitHub Issues / PR discussions (or `_local/evidence/`) | No | Keep `docs/` limited to living state, errata, and active runbooks. |
| Final conclusions and regression prevention | `openwrt/target/mt6990/patches-6.18/`, `src/`, `tools/check/`, `docs/architecture.md`, or `docs/runbooks/` | Yes | Land root-cause conclusions as code comments, formal patches/tests, and CI/config guards. |

## Abort conditions

- The box wedges or the console goes deaf: stop, follow
  recovery; the image is untouched, so a soft reboot - or at
  worst the runbook's cycle - restores it.
- The candidate needs a manifest or rcS change to behave: that is rung 3 by
  definition; stop the session, build an image, drill it.

## Evidence

The ladder's costs are the 2026-11-18 fw-schedule round's own history: three
image-level defects (a schema misread, a roster slot, a console line) cost
three builds and five failed stage/accept steps in one evening
((local workstation capture)); the schema misread was a
single-daemon defect a dev loop could have caught on the box without an
image. The recipe itself was measured on 2026-11-19 with the image's own
v5fw as the candidate, including the restart-verb behavior, the roster's
identity rule, the chmod step and the second-supervisor incident with its
recovery:
(local workstation capture).
