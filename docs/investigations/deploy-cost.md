# What a deploy costs, measured

[deploy.py](../../tools/devkit/deploy.py) is the normal path to an image on the
box ([ADR-0025](../adr/0025-update-chain.md)). Its cost had been quoted as one
number - "4 m 33" - which is enough to plan a round and not enough to improve
one. This page is the breakdown, the two fixes that came out of it, and what is
left.

## 1. The breakdown

Six runs of 2026-11-20, each with the same bundle shape (a 32 MiB signed boot
image, a 32 MiB update kernel, an 18.7 MiB rootfs = 85.9 MB), timed by the
per-step seconds `deploy.py` now writes into `report.md`:

| step | dev.5 | dev.6 | dev.7 | dev.8 | what it is |
|---|---:|---:|---:|---:|---|
| bundle | 3 | 4 | 4 | 4 | usign signs the tar in WSL |
| push | 108 | 108 | 92 | **10** | the bundle reaches `/data/v5/update` |
| verify | 2 | 3 | 2 | 2 | `v5update verify` on the box |
| apply | 16 | 17 | 16 | 17 | backup, write the update kernel to p25, reboot |
| wait | 55 | 54 | 68 | 69 | two reboots, no SSH in between |
| audit | 87 | 88 | 61 | **60** | identity + the plane at the down bar |
| commit | 1 | 0 | 1 | 1 | `v5update commit` |
| **total** | **273** | **273** | **244** | **163** | |

Evidence: (local workstation capture) (untracked; each
deploy directory keeps its own `state.json` and `deploy.log`).

## 2. The push was not the pipe

The obvious reading of 108 s for 85.9 MB is "0.79 MB/s, so the network is slow".
It was not: paramiko was streaming 900 KB chunks, one channel per chunk, and
replacing that with a single system-ssh channel (`ssh host "cat > path"`, the
file on stdin) moved the same bytes in **8.2 s**, 10.5 MB/s, measured on the box
the same evening.

What was left after that was worse: the step still took 92 s. The bundle was
being hashed **twice on the box** - once before the rename, once after - with
busybox's `sha256sum`. Measured on one 18,583,552 B file:

| hasher | time | rate |
|---|---:|---:|
| `v5sha256` (AF_ALG, the CE-backed sha256 [ADR-0025](../adr/0025-update-chain.md) names) | 0.16 s | 116 MB/s |
| busybox `sha256sum` | 9.03 s | 2 MB/s |

Two hashes of 85.9 MB at 2 MB/s is 84 s, which is the step. `push.py` now runs
`v5sha256 PATH || sha256sum PATH` and parses the first word, so a box without the
binary still works: **92 s → 10 s**, and `--skip-if-match` ("does the box already
hold this?") **42 s → 1.1 s**.

## 3. The audit was adding two clocks

The audit waits for the health plane (`--settle-s`, 60 s) and then runs the
identity checks: two box-side hashes of p25 and the p26 prefix. They do not
depend on each other, and they ran one after the other, so 87 s was 60 + 27.
`boot_audit.py` now starts the identity checks in a thread beside the settle and
joins them before judging: the audit costs the longer of the two clocks, not
their sum - **87 s → 61 s**. A failure in either thread is re-raised in the
caller's thread, so a broken hash still fails the audit instead of disappearing
into a thread.

`wait_for_boot` polled every 5 s; it polls every 1 s, which cannot hurt and
sometimes saves four.

## 4. What is left

- **69 s of reboots.** The chain reboots into an initramfs that writes p26 and
  p25 with nothing mounted, then reboots again. Both are the design, not slack.
- **60 s of settle.** It waits for rows that commit on a 60-120 s cadence at this
  venue (`time.sync`, `uplink.login` read `unknown` on every boot for reasons
  the venue owns). A shorter settle would start judging before the plane has
  spoken; the honest way to shorten it is a readiness signal from `v5health`
  ("every row has been judged once"), which is a change to that daemon and its
  contract, not a number in this tool.
- **Phase 1 runs `/data` out of free space.** Measured 2026-11-26 on the
  `alpha.39.dev.1` chain, from the box's own ledger: at 14:54:20Z `data.free`
  went `ok -> down` with `used=2555838464 free=0`, and `logd.disk` followed
  with `health.logd_disk=critical`; both were back at 14:54:35Z, with
  151,060,480 B free. The bundle (89 MB), the backup pair it takes first
  (55 MB) and what it extracts all land on a partition that starts with
  about 150 MB of headroom. It cost 15 s of that deploy and nothing else,
  and it is not fixed: a box with one more day of logs on `/data` fails the
  backup instead. `v5update apply` checks the floor, not the space.
- **The bundle is 86 MB because it carries two 32 MiB images that change once a
  week.** With the push at 10 s this is no longer the bottleneck for time, but it
  is 86 MB of eMMC write per deploy and 32 MB of p25 rewrite. A bundle that
  carries only what changed needs the box to prove "p25 already holds exactly
  this image" before skipping it, which is a change to `v5update`'s apply path
  and its own round.
