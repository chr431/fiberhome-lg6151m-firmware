# V4 to V5 migration ledger
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/v4-migration.md`; see [what `docs/archive/` means](../README.md).

> The V4 workspace (the directory that holds this repository as a sibling)
> holds five weeks of board work. This page records what crossed into V5, what
> was deliberately left there, and why, so that nobody migrates the same thing
> twice or rebuilds a wheel that already exists in either tree.
>
> Rule applied throughout: a V4 file is migrated only when V5 needs the fact or
> the mechanism **now** and cannot obtain it from its own sources. Everything
> else stays in V4 and is consulted where it lies.

## 0. What was scanned

| Location | Content | Outcome |
|---|---|---|
| workspace `AGENTS.md` | V4 operator handbook: bootctrl semantics, raw-shell rules, trap table | distilled into [board-facts.md](../../reference/board-facts.md); the judgement rules already live in the V5 `AGENTS.md` |
| `lg6151m-public/` | V4 firmware repository: 50 docs, 40 tools, the `gw/` shell stack | tool ported and facts distilled; the stack stays (section 3) |
| private authentication-plugin repository | a fork holding the uplink client and its build | metadata only; nothing copied, by design (its name is one of the private terms) |
| `analysis/` | vendor kernel, module and daemon binaries plus RE sweeps | binaries never enter git; the sweeps stay for later (section 4) |
| `_re/` | reverse-engineering reports (`A_boot`, `B_daemons`, `C_modem`, `D_kernel`, `E_web`, `M_*`) | not copied; cited as a later source (section 4) |
| `official-client/` | vendor Windows client installer and unpacked payload | not copied: binary, and its name alone is a private term |
| `tmpfiles/`, `tools/oneoff/` | 220 scratch artefacts and frozen one-off scripts | not copied: scratch by definition |

## 1. Migrated

| V4 source | V5 destination | What changed |
|---|---|---|
| `lg6151m-public/tools/device_lock.py` (v2) | [tools/devkit/device_lock.py](../../../tools/devkit/device_lock.py) | ported, not copied: staleness 15 min per [access.md](../../access.md) section 5 instead of 30, takeover requires `--reason` and is written to the history file, lock lives in this repository's `_local/`, argparse CLI, 11 host-only tests in `tests/unit/test_device_lock.py` |
| `AGENTS.md` trap table, `lg6151m-public/docs/OPERATIONS.md`, `lg6151m-public/docs/ARCHITECTURE.md` claim `CLM-LED-WRITE` | [board-facts.md](../../reference/board-facts.md) | rewritten as a reference page: bootctrl layout and history, slot-B behaviour, LED/GPIO map, no-RTC, vendor-rootfs tool facts; every entry attributed to a measurement or a claim, open questions left open |

The device-lock port also settles a contract V5 had already written down but
not implemented: [access.md](../../access.md), [roadmap.md](../../roadmap.md) and
[reliability.md](../../reference/reliability.md) all require the lock, and `docs/charter.md`
lists `device_lock` as a `tools/devkit/` responsibility. Until this port
there was no tool behind it, and the 2026-11-10 slot switch held the lock by
hand.

## 2. Already in V5 - do not port these again

| V4 mechanism | V5 owner | Note |
|---|---|---|
| `tools/lk_write.py` (per-line ack, md5 veto) | [tools/devkit/lk_write.py](../../../tools/devkit/lk_write.py) | already ported; keep the ack marker and md5 veto if you touch it |
| `tools/lk_flash_v4.py` + on-device gated plan | [tools/devkit/lk_flash.py](../../../tools/devkit/lk_flash.py) | gated plan, whole-partition readback, bootctrl last |
| `tools/lk_flip2.py` | [tools/devkit/lk_bootctrl.py](../../../tools/devkit/lk_bootctrl.py) | same 10-byte write, now with a readback gate |
| LK trap sequence | [tools/devkit/lk_console.py](../../../tools/devkit/lk_console.py) | 15 ms Ctrl-C barrage, `init=/bin/sh`, heap exhaustion, `/data` mount |
| `deploy.py put` (atomic mv, md5 re-check, chunking) | [tools/devkit/push.py](../../../tools/devkit/push.py) | now SHA-256 and a pinned host key; **permissions are still not preserved** - `chmod 755` exec scripts after a push |
| `tools/leak_check.py` | [tools/check/leak_check.py](../../../tools/check/leak_check.py) | V5 version takes the private terms from an untracked file, scans git history with `--history`, and carries its own `--selftest` |
| four-fold p26 gate | [tools/devkit/p26_gate.py](../../../tools/devkit/p26_gate.py) | host-side gate over an image or tree; the on-device run is in [lk-raw-shell.md](../../runbooks/lk-raw-shell.md) |
| `tools/serial_cmd.py`, serial flash/pull helpers | [tools/devkit/serial_cmd.py](../../../tools/devkit/serial_cmd.py) and siblings | one process per call, answers the cursor query itself |

## 3. Reviewed and left in V4

| V4 asset | Why it stays |
|---|---|
| the private authentication-plugin repository | V5 keeps uplink authentication as a neutral socket ([uplink-socket.md](uplink-socket.md)); the plugin body stays in its private repository and must not reappear here. The private-term scan is the gate |
| `lg6151m-public/gw/` shell stack (watchdog, led_mgr, wan_agg, v3httpd, log_keeper, svc_lib, netlock, dial_keeper, ccmni_up, wifi_up) | written against the vendor 5.15 rootfs, its daemon set and its `/data/gw` layout. V5's service plane is C (`src/v5state`, `v5super`, `v5logd`, `v5health`) with a published-state contract. The **lessons** were harvested (watermark timing, absolute-level LED writes, alive() criteria); the code would fight the new architecture |
| `lg6151m-public/gw/*.ko` (`v3_fix.ko`, `v3_steth.ko`, `healthdog.ko`), built outside kbuild for the vendor `5.15.134` | never cross. `v3_fix.ko` is the writer of V4's 32B-record SIGSEGV family: its TTL hook recomputes the IPv4 checksum with vector instructions in interrupt context without the FP save, proven by loading and unloading it on the vendor firmware ([2026-12-04-sigsegv-root-cause.md](../../investigations/2026-12-04-sigsegv-root-cause.md)). V5's kernel refuses the module by its vermagic; any out-of-tree module is built through kbuild, or wraps its vector code in `kernel_neon_begin()` |
| `tools/deploy.py`, `vercheck.py`, `VERSIONS.tsv` registry | V4's registry and its manifest model are V4's source of truth. V5 registers tools in [TOOLS.tsv](../../../tools/TOOLS.tsv), versions in `VERSIONS.tsv`, and gates them with `v5check` |
| `tools/selftest.py` (130 KB), `drill.py`, `incident_audit.py`, `cfg_heal_drill.py` | the measurement rig for the V4 firmware's services and its incident ledger. V5's acceptance is per phase (P* documents) and its health model is `v5health`; porting the rig would port the subjects too |
| V4 docs `ARCHITECTURE.md`, `FINDINGS.md`, `SIGSEGV_*.md`, `OPERATIONS.md`, `VENDOR_MAP.md`, `STATE_BUS.md`, `SVC_MEASUREMENT.md` | they describe the V4 firmware as it was. Where a conclusion is still true it was moved into a V5 page (board facts, or the P4/P5 investigations); the remainder is V4 history, kept at V4 paths |
| vendor binaries, firmware, EEPROM dumps, extracted trees | never enter git in either tree. V5 tracks names, sizes and SHA-256 only: [firmware.lock](../../../firmware.lock), [binary-inventory.tsv](../../reference/binary-inventory.tsv) |
| credentials, APNs, device passwords, keys | V4 keeps them in its `_local/secrets`. V5 needs none on the SSH path - the transport is key-only (private key under `_local/keys/`, [access.md](../../access.md) section 3) and no V5 tool reads a credentials module. Nothing crosses |

## 4. Worth pulling later, when a phase needs it

| V4 asset | Needed by | What migration would involve |
|---|---|---|
| `lg6151m-public/docs/VENDOR_MAP.md` (218 lines: vendor rc.d order, sysmgr, Web/WAF, cloud channel) | P5 modem, and any work that must run vendor code first | extract the boot-chain and modem sections into `docs/investigations/p5-modem.md` as citations; do not copy the whole map |
| V4 NE accounting (`core_meta.sh` as `core_pattern` wrapper, `ne_events.tsv`, aee mtime cross-check) | the R1.5 crash-evidence row in [reliability.md](../../reference/reliability.md) | design note first (ADR), then implementation in V5's own service model |
| V4 lab-kernel instrumentation (`docs/LABKERNEL.md`, `tools/labkernel/`) | any kernel-side probe V5 needs | re-evaluate against V5's kernel build; the V4 instrument kernel is not source-compatible |

## 5. Conventions applied to everything above

- front matter with an owner and a review interval; listed in the docs index
  (`python3 tools/check/docindex.py`);
- one fact, one place: pages link to the existing owner instead of repeating it;
- English prose, relative links only, no absolute host paths as links;
- no credential, APN, MAC, private term or vendor binary: `make leak` is the
  gate;
- a tool is registered in `tools/TOOLS.tsv` and ships a host-only test.
