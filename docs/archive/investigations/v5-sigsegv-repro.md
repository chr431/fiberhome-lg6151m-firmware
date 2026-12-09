# The V4 32B-record SIGSEGV family, tested on V5: not reproduced

Status: **superseded on 2026-12-04 by [the root-cause page](../../investigations/2026-12-04-sigsegv-root-cause.md)**. The negative below stands; the reproduction target it was measured against does not. V4's "injection engine" was V4's own kernel module `v3_fix.ko`, and the family is reproduced and removed on the vendor firmware by loading and unloading that one module. The page is kept as the record of the 2026-11-19 night and is not updated further.

> V4's stubborn SIGSEGV problem (an external 32-byte structured write landing
> on a live `va_list`, `lg6151m-public/docs/SIGSEGV/VERDICT.md` v3) ended in a
> verdict of a post-MPU injection engine inside the storage subsystem, below
> every reachable control plane, armed only in the vendor kernel environment
> and scaled by client data-plane traffic. V5 replaces that kernel with a
> source-built one - so the first question is empirical: does the family act
> on V5 at all? This page records the 2026-11-19 night reproduction attempt
> and its honest negative, the boundaries of that negative, and what would
> make the claim stronger. The roadmap already positioned this correctly
> ([roadmap.md](../../roadmap.md) R11: V5 does not promise to eliminate
> SIGSEGV; soak-period NE is recorded and attributed, not gated) - this page
> is the first attribution input.

## 1. What V4 established (the reproduction target)

Four constraints from the V4 verdict, each measured on the V4 firmware
(claims C-171/C-191/C-204/C-213 there):

1. The record is written from **outside the victim**, frame-relative, onto
   the live `va_list` - it lands even while the victim is blocked or spinning
   in pure user mode.
2. The writer **requires the vendor kernel environment**: a minimal lab 6.18
   kernel (no WiFi/CCI/clients) drew zero writes in 3600 s x2 windows while
   the vendor background expected 22-36 records.
3. The rate **scales with data-plane traffic**: client-hot 13.9-20.3/min,
   no-client 0.60/min, masked floor 0.20/min; local-INPUT UDP (ug1, 3x800pps
   to :37777) lifts a capable boot to 7-68/min.
4. The rate is **boot-phase gated** (some boots ~100/min, warm restarts of
   the same kind 0-2/min), so single-boot negatives are weak by construction.

The detector V4 converged on (`scanary_ro_v25`, a self-scanning canary with
a poisoned 8 MB decoy) is fail-closed: planted records must be found (T1..T4
self-tests plus a continuous liveness probe), so a zero is a measured zero,
not a silent instrument.

## 2. What ran on V5 (2026-11-19, 02:43-03:26)

The box: slot A, kernel `6.18.44-v5 #29` (mainline + the openwrt-mt6990
fork's 535 patches, source-built), image `5.0.0-alpha.31.dev.4`. The V4
instrument binary was reused as-is from the shared `/data` partition (md5
`b8b0a22a…` = V4's in-service build; five-tuple in the evidence README) and
its self-tests passed on the V5 kernel on every launch. Two boot generations
(soft reboot between), two canary instances each, one idle and one flooded
window per generation; the amplifier recreated V4's ug1 exactly (3x800pps,
321 B, port 37777) and its delivery was verified against the device's eth0
receive counters (1.44 M and 0.72 M packets landed).

| generation | boot | uptime covered | windows | external records |
|---|---|---|---|---|
| 1 | bcefeeaa… (warm, 01:37 flash boot) | 64-97 min | 594 s idle / 623 s flood / 305 s post | **0** |
| 2 | 94a20984… (soft reboot 03:14) | 2-12 min | 311 s idle / 319 s flood | **0** |

Scanner health was proven in-window (335k+186k scan passes, all liveness
probes ok, `probe_bad=0`, zero self-crashes), and the box itself showed zero
SIGSEGV/GP in dmesg and zero service restarts across both boots. Pooled
exposure ~4,700 instance-seconds: the rule-of-three 95% upper bound is
**~0.04 records/min**. Every regime V4 ever measured sits above that floor -
even V4's quietest (0.20/min masked floor) expects ~15 records in this
exposure (P(0) ~ e^-15). Evidence:
(local workstation capture) (dual-end md5 on every log).

## 3. What V5 actually runs tonight (the necessary-condition comparison)

V5 is not the lab kernel of V4's constraint 2 - most of the "vendor
environment" is present, as source:

| V4 necessity candidate | on V5 tonight |
|---|---|
| modem bring-up (CCCI/DPMAIF/CCMNI) | present and working (`CONFIG_MTK_CCCI_DEVICES`/`ECCCI_CCIF`/`DPMAIF` data plane 3/`NET_CCMNI` built in; ccmni0-20 + wwan0 up; `/proc/ccci_*`) |
| MED coprocessor | firmware loaded, engine alive (`CONFIG_MTK_TINYSYS_MEDMCU(_RV33)`; `/proc/medhw/cr_dump` readable, INT_MNG block at 0x15b13000) |
| WiFi | mt7992 via **mt76/mt7996e** (upstream driver family), AP up, zero clients at 03:00 |
| WED/PPE/hw_nat offload | `CONFIG_HW_NAT=y` compiled in but no `/proc/hw_nat`, no nft flowtable, no `mtk_wed` anywhere - no offload path is active |
| EMI MPU/ISU surface | no interface node exists (`/proc/emi*`, sysfs misc absent) - whatever programs the MPU on V5, it is not observable from the box the way V4's was |
| local-INPUT traffic | exercised hard (1.44 M + 0.72 M flood packets, delivered) |

So the negative is *not* explained by "the modem stack is missing". It is
consistent with the arming condition living in a piece V5 does not run - the
vendor boot chain's engine configuration, the inactive offload path, the
EMI/ISU bring-up - or with the engine being present but dormant in every
phase V5 sampled. Which of these is true is exactly what a positive
reproduction would discriminate, and none can be told apart tonight.

## 4. Boundaries of this negative (what it does not say)

- **Two boot phases, not all phases.** V4's high-lambda example sat at uptime
  18-28 min (C-338); generation 2 covered 2-12 min, generation 1 the hour
  after a warm flash boot. Boot phases V5 has not sampled may exist.
- **No WiFi client window.** V4's strongest lever (client data-plane traffic,
  10-30x over no-client) needs a real client association; none was available
  at 03:00. The ug1 flood was the best single-host lever and it was fully
  delivered.
- **Shape assumption.** The detector matches the V4 record shape
  (`{A, 0, {len, ip}, 0}`). If the engine existed on V5 with a different
  payload shape, this instrument would not see it. V4's shape was stable
  across all its rounds, so the assumption is inherited, not re-proved.
- **Uplink was down** (operator authenticator refusing, environment issue
  diagnosed 2026-11-19 earlier in the night): the WAN data plane contributed
  nothing to either window.
- One board, one night; V4's rate also drifted with slow device state.

## 5. Next inputs, cheapest first

1. **A daytime window with a real WiFi client moving traffic** while canaries
   run - the one V4 lever never exercised here; this is the single strongest
   remaining reproduction condition.
2. **V5's own NE ledger** ([reliability.md](../../reference/reliability.md)
   R1.5): an image-side crash-evidence row (record NE events with argv/fault
   address like V4's `ne_events.tsv`, in V5's service model). Every soak boot
   since 2026-11-10 has run printf-heavy musl binaries - V4's natural victims
   - with no family event on record anywhere; a ledger would turn that
   anecdote into the standing attribution channel R11 already assumes.
3. Optional: a canary window deliberately covering uptime 18-28 min after a
   soft reboot (V4's high-phase example), cheap to fold into any drill.
4. If a reproduction ever lands, V5 holds the whole kernel as source: the
   ablation experiments V4 could not run safely (no vendor binary patching,
   no `rmmod` roulette - build the kernel without a suspect driver) become a
   normal drill cycle, and `docs/reference/vendor-components.md` gains its
   answer by measurement.

## 6. Relation to prior V5 "SIGSEGV" mentions

- [p1-build.md](../../runbooks/p1-build.md) §10.1's "user space is dead" boot
  was the lab-kernel profile running the V4 scanary instrument's 1800 s
  self-rewrite window by mistake - an instrument artifact, not the family.
- [mipc-wan-cli-behavior.md](../../investigations/mipc-wan-cli-behavior.md) records vendor
  binaries that segfault under the V5 loader or on empty argv - property
  defects of those binaries, unrelated to the external-write family.
- Neither incident is evidence either way for this page's question; both are
  listed here because a future reader will meet them first.
