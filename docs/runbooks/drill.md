# The drill: the flash loop of last resort

> **Since 2026-11-20 this is the exemption, not the loop.** A normal image goes
> in through the signed symmetric A/B update chain ([deploy.py](../../tools/devkit/deploy.py),
> ~75 s, 1 soft reboot, no serial port: [update.md](update.md)), and the drill
> is kept for the cases the chain cannot cover - disaster recovery when neither
> V5 slot boots, bootstrapping pre-chain images, or testing LK recovery itself.
> Since **2026-12-02 ([ADR-0050](../adr/0050-dual-v5-ab-slots.md))**,
> [`lk_flash.py`](../../tools/devkit/lk_flash.py) supports both `p25/p26` and
> `p38/p39`, while `drill.py` itself continues to target Slot A (`p25`/`p26`).
> It costs 9-16 min because it stages over SSH and then drives LK on COM6,
> holding the console for the whole write. The ladder and the measured cost of
> each rung are [dev-loop.md](dev-loop.md).

`make drill` is the loop this project used to type by hand several times a day:
record what slot A holds, decide from its own hashes whether the pair on it is
already the target, move and flash only what differs, wait for the box to come
back, and prove it came back healthy and identical. The tool is
[drill.py](../../tools/devkit/drill.py); what it proves is
below, and `_local/flash-state.tsv` still owns what the slot holds
afterwards.

## What it runs

| step | what it does | fails when |
|---|---|---|
| 1. preflight | takes the [device lock](../../tools/devkit/device_lock.py), reads kernel, both partition hashes (p25 whole, p26 image-sized prefix), `/etc/v5-release`, bootctrl bytes, the `/data` device and free space, whether `/data/v5/dev` carries dev-loop artifacts, and the health verdict | SSH is down, the lock is held, an image named on the command line is missing |
| 2. decision | compares the slot's own hashes with the local images: flash, or skip the whole write | a hash that could not be read defaults to the write |
| 3. stage | makes `/data/v5/update` and `/data/v5/tmp` itself (V5's image lays them out; the V6 prototype has no `/data/v5`), then pushes both images to `/data/v5/update` over key-only SSH as `root` ([push.py](../../tools/devkit/push.py); measured 0.77 MiB/s paramiko, 3.0 MiB/s system ssh) and hashes them on the device; a file already there with the same hash is not sent | the directories cannot be made, a transfer or the device-side hash disagrees |
| 4. flash | [lk_flash](../../tools/devkit/lk_flash.py) arms its Ctrl-C trap, the device is asked to `reboot`, and the plan writes p26, p25 and bootctrl behind its own gates; a partition whose pre-read already matches its digest is skipped | the trap never arms, a gate refuses, the upload stalls |
| 5. boot | asks SSH whether the box is already up, otherwise waits on the console ([serial_boot](../../tools/devkit/serial_boot.py)) and then for SSH | SSH does not answer inside the deadline |
| 6. accept | health `overall == ok` inside a settling window, `/etc/v5-release` version and `dirty`, whole-partition p25 sha256, p26 prefix sha256; `--skip-rows` names rows the venue cannot satisfy and the report records the exemption | an identity check disagrees (exit 1); a plane-only miss is exit 3 with the not-ok rows listed |
| 7. report | writes `_local/evidence/<stamp>-drill/report.md` with the step table, and the raw logs beside it | - |

The lock is released in a `finally`, so a failing step - or Ctrl-C - never leaves
the box claimed.

## How to run it

    make drill
    python tools/devkit/drill.py --rootfs out/release/rootfs-5.0.0-alpha.30.squashfs --boot _local/build/p1-g16/boot-g16.img

`--dry-run` prints the steps and touches nothing. `--skip-flash` proves the
tail (boot, acceptance, report) against whatever the box is running now, even
when the images differ. `--force-flash` writes both partitions even when the
slot already holds them (suspected bit rot, a damaged partition).
`--resume [DIR]` continues the newest failed session - or DIR - and refuses to
run toward images other than the ones it recorded; a plain rerun of the same
command resumes too, because every step re-verifies what it was going to do.
`--trap-timeout` and `--flash-timeout` bound the LK step: a stalled console
upload is the one failure that can hold the port indefinitely.
`--skip-rows uplink.login,uplink.wire` is the venue's exemption: the named
health rows are left out of the verdict (boot_audit's own `--skip-rows`) and
listed in the report as an exemption, so a pass on a network that cannot
satisfy a row tonight never reads as a clean one.

Exit codes: **0** green; **1** a step failed (the report says which);
**2** wrong arguments; **3** the flash identity held - version, `dirty` and
both partition hashes - but the health plane never published `ok` inside the
settle window. Exit 3 is a tail to re-judge, not a flash to redo: rerun the
same command (or `--resume`), and read the not-ok rows the report now lists.

## When a drill flashes

The drill decides from the slot's own hashes, not from habit:

| the preflight read says | what the drill does |
|---|---|
| p25 and p26 both equal the local images | **no flash at all** - stage and flash are skipped, the decision and its evidence land in the report; the box is already running exactly this pair |
| one partition differs (the common rootfs-only iteration) | flash, but the unchanged partition is pre-read on device, proved equal and not written (`lk_flash --skip-if-match`) |
| both differ, or a hash could not be read | the normal flash: every write behind its own gates |
| `--force-flash` | the write runs even on a perfect match - the operator's call for suspected bit rot or a damaged partition, and the gates still verify it |

Two invariants hold in every row. **A skip is proved, not assumed**: the same
read that would verify a write is what skipped it, so a skipped session and a
flashed session end with the same evidence in the report. **Nothing writes
outside `lk_flash`'s gates** - skipping removes a write, it never adds a path
around one.

The drill is the fourth rung of the iteration ladder, and the only one that
does not depend on anything already booting: host tests first, `/data` dev-loop
second, the update chain third for an image-level change, and the drill when
none of those can reach the box or when the chain itself is what is being
tested. The ladder, and when a change belongs on which rung, is owned by
[dev-loop](dev-loop.md).

A failed session does not start over. Each step is idempotent where evidence
allows - staging re-verifies what is already on `/data`, the flash decision
re-reads the slot, a matching partition is not written again - so the resume
path for every red except a wedged box is: read the report, rerun the same
command. When a flash step fails, the drill itself puts the box back
(`exec /sbin/init` behind a probe that tells the raw shell from a live
system) and records what slot A holds, so a half-written pair is visible
before the next session, not discovered by it.

**Images are built outside the drill.** It flashes two files it is given; it does
not run the rootfs recipe, the kernel build or the vendor signing step. A p25
rebuild that skips signing boots nothing, and the recipe for that step is
[boot-image-signing](../reference/boot-image-signing.md).

## What it does not prove

- **Not a release gate.** It proves one box booted one pair of images and
  answered for itself; `make check` and the checklist own correctness.
- **Not assembly.** The artifacts are inputs: a drill of stale files proves the
  loop, not the tree.
- **Not the vendor plane.** No vendor userspace is involved.

## Measured (2026-11-18)

Two green runs of `alpha.30` + `boot-g16`, **611 s and 612 s end to end**
(10.2 min):

| step | seconds | note |
|---|---|---|
| preflight | 17 | six reads over SSH |
| stage | 72 | both images over TCP; the transfer itself is 0.6 s, the rest is the device's own `sync` and hashes |
| flash | 198 | `lk_flash` uploads its plan to the LK raw shell line by line and gates each write |
| boot | 42 | SSH answered 42 s after the reboot |
| accept | 36 and 266 | the health plane's last two rows, not the tool - see below |

**The variable part is the plane, not the drill.** `time.sync` waits for an
SNTP reply and `uplink.login` for the operator's login to authenticate, so the
verdict arrived 10 s after one flash boot and 266 s after the next, same
images; the fw-schedule round later watched a green boot take ~7 min to
converge, which is why `--settle` now defaults to 600 s. The step prints what
it is waiting for, and a plane that never converges inside the window ends the
session as exit 3 with the not-ok rows listed - a tail to re-judge, not a
flash to redo. **The boot wait is 42 s, not 271 s:** reading the console before
SSH cost 240 s on every green run waiting for a marker a healthy box may not
put on the wire, so the step now polls SSH and spends the console only when
SSH never arrives.

## Measured with the decision path (2026-11-19)

Two runs of the new path, same box, an hour apart:

| run | what the decision read | what ran | total |
|---|---|---|---|
| same images (`alpha.31.dev.2` + `boot-g16` on the slot) | both hashes equal | **nothing written** - stage and flash skipped, straight to the tail | 192 s, of which 150 s was the settle window waiting a plane that image cannot converge (exit 3) |
| rootfs-only change (`alpha.31.dev.3`) | p25 equal, p26 differs | staging skipped both files (already on `/data`, no kick, no transfer); the plan wrote p26 and **skipped p25 after its pre-read** | 981 s: preflight 25, stage 44, flash 224, boot 42, accept 629 (waited the full settle on two uplink environment rows; identity green, exit 3) |
| the morning-after rerun of that same `dev.4` pair (2026-11-19 07:48, the authenticator back) | both hashes equal | **nothing written**, no reboot (SSH after 0 s), accept green in 25 s - the exit-3 tail resolved to **exit 0** exactly as the split intended | **67 s** (evidence `2026-11-19-0748-drill`) |

The flash step at 224 s sits ~25 s above the 198 s both-write baseline: the
skip path pays one extra pre-read of p25 (~15 s) and of the p26 it is about to
overwrite. What it buys is the 32 MiB dd + sync + verify read (60-90 s) on
every run where p25 is unchanged - the common iteration - and the whole flash
plus staging plus a reboot when nothing changed at all. Evidence:
(local workstation capture), (local workstation capture).

## Failure modes seen while building it

- **A dead trap leaves a recovery shell, not a normal boot - and the drill now
  recovers on every flash-step failure, not just the timeout.** Killing
  `lk_flash` while it holds LK makes LK fall back to booting the kernel with
  `init=/bin/sh`: the console shows a shell with the rootfs mounted and no user
  space, `/run/v5` empty, SSH dead. `exec /sbin/init` on the console hands it
  back to the real init without a power cycle. The catch is that the same
  failure can also leave the box still booted (the trap never armed) or at
  LK's own prompt, and `exec /sbin/init` is correct only in the first case -
  on a booted box it would start a second init. So `recover()` probes first:
  `/run/v5` exists exactly when rcS has run (it is created by rcS and absent
  from the image), and only a probe that answers the raw-shell marker gets the
  `exec /sbin/init`. The marker carries `$$`: the console echo prints it
  literally and the shell expands it to its pid, so the echoed command line can
  never be read as the answer. The old probe ended in `echo BOOTED`, and on
  2026-12-12 the echo of that command line made a raw shell read as
  already-booted - the `exec /sbin/init` was skipped and the box stayed at the
  shell. One Ctrl-C goes first: a line the console cut short leaves the shell
  at a `>` continuation, and the probe would be swallowed into it (measured the
  same day, after a 582-character decode line was cut at ~500); the Ctrl-C
  aborts the line and brings the prompt back. A recovered box gets its slot-A
  hashes read into the failure detail, so a half-written pair is visible in the
  report. The [lk-raw-shell](lk-raw-shell.md) runbook covers the LK side of the
  same visit.
- **A health verdict needs a settling window.** A boot is not healthy the
  instant SSH answers: the plane publishes `ok` only after its rows converge
  (10 s after a flash boot on 2026-11-18, and `unknown` with 28/29 rows before
  that). Sampling once failed two drills on boxes that were healthy a minute
  later, so acceptance waits inside a bounded window and records what it saw.
- **The console boot marker is a convenience, not the claim.** `rcS` writes
  `V5_ROOTFS_READY` straight to `/dev/console`; the `=== v5 boot` line goes to
  the *log file*. A missed marker is recorded and the step falls through to
  SSH, which is what "it came back" actually means.
- **The wired port can come back with no carrier.** Twice on 2026-11-18 the
  box booted healthy and stayed quiet on the wire: `br-lan` held 192.168.9.1,
  dropbear was running, the health plane said 29/29 `ok`, and
  `/sys/class/net/eth0/carrier` was `0`, so ARP went nowhere and SSH timed
  out. `ip link set eth0 down; sleep 2; ip link set eth0 up` re-negotiated the
  PHY and SSH came back. The drill bounces the port once, 45 s after the boot
  wait starts, and says so in the step's detail.
- **An undrained stdout stops the tool mid-flash.** When a wrapper captures
  the drill's output and does not read it, `print` blocks on the full pipe and
  the tool stops driving the console with the port held (measured twice on
  2026-11-18). Run it in a terminal, or redirect to a file - never into an
  unread pipe.
- **A leftover reader from an older session can eat the console for good.**
  The first `alpha.31.dev.3` attempt (2026-11-19 0033) failed at stage with
  the kick unconfirmed - no `KICK_OK`, no `KICK_NO` - and the reason was the
  old verify command's `sed` line-prefixer left over from the 2026-11-18
  failed session, still alive with stdin on `/dev/console`: it split every
  typed line with the shell, so commands echoed and never executed. This is
  the same family serial_put clears before each chunk (`^C`, `pkill`,
  `stty -echo`). When SSH is alive the diagnosis is one command from the
  inside: `ps w | grep -E 'sed|awk|cat|head'` and a look at which pids hold
  `/dev/console`; kill the reader, rerun the drill - staging re-verifies, so
  nothing restarts from zero. The new awk-wrapped verify command cannot leave
  this particular reader behind, but the class is bigger than one command.
- **A typed line is swallowed when the line editor's cursor query goes
  unanswered, and the fix is to answer it before typing.** BusyBox's line
  editor emits `ESC[6n` and blocks until a terminal replies with a cursor
  position; `serial_cmd` replied only when the query arrived inside its own
  read window, so a query emitted while no client had the port open was
  never answered and the editor kept swallowing input. That is consistent
  with every 2026-11-18 observation - three drills lost the staging kick
  (`actively refused` after the whole connect window) while the same kick by
  hand came up in a second - and it is why `serial_cmd` now sends the reply
  unconditionally before it types anything. `devput`'s kick also asserts:
  the compound command starts the listener and asks the device whether
  anything is listening (`KICK_OK` / `KICK_NO`), and the tool retries on
  that answer. A confirmed `KICK_OK` followed by a 33 MB transfer in the
  same minute is what proves the kick path works.
- **The staging verify used to lie, and its lie looked like a bad write.**
  `device_sha256` types `sync; sha256sum <path>` and the answer comes back on
  the same transcript as the echoed command line; with the old `sed`
  line-prefix the echo itself could be parsed as the answer, and the tool
  reported `device digest mismatch: echo` - a false accusation about the media
  (2026-11-18, one drill). **Fixed:** the device now wraps the digest as
  `VD<hex>DV` with awk, and the echo carries quotes and a space where the hex
  would have to be, so only the executed pipeline can produce the shape the
  parser accepts; the host test pins the echo-trap transcript. The three
  retries still turn a lost line into a retry, and silence stays silence.
- **`release.version` compared the box with `VERSION`.** Every intermediate
  image (`<stage>.<next>.dev.<N>`, AGENTS.md 5) therefore failed acceptance by
  construction, and a drill that always fails one row is a drill nobody
  reads. Since 2026-11-18 the expected version comes from the image's own
  name (`rootfs-5.0.0-alpha.31.dev.1.squashfs` -> `5.0.0-alpha.31.dev.1`),
  with `VERSION` only as the fallback for a hand-named file.
- **`df` and `mount` run blind on this image.** There is no `/etc/mtab`, so
  BusyBox `df -k /data` prints `can't find mount point` on a box whose `/data`
  is mounted; the drill reads `/proc/mounts` and `stat -f` instead. Worth fixing
  in the rootfs, and worth remembering before believing a "missing mount".
