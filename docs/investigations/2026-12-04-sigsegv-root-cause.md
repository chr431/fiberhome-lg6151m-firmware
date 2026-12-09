# The 32B-record SIGSEGV family: root cause and verdict (2026-12-04)

> The [2026-11-19 page](../archive/investigations/v5-sigsegv-repro.md) asked whether V4's SIGSEGV family
> acts on V5, and closed an honest negative against V4's own reproduction
> target: an "injection engine" in the vendor kernel, below every reachable
> control plane, scaled by client traffic (`lg6151m-public/docs/SIGSEGV/VERDICT.md`
> v3). This page ends the archaeology. The writer is not in the vendor image.
> It is V4's own kernel module `v3_fix.ko`: its netfilter hook recomputes the
> IPv4 header checksum with compiler-vectorised NEON instructions in
> interrupt context without saving the FP state, so the vector registers of
> whatever task is current are replaced by four words of packet header.
> Loaded on the pure vendor firmware it reproduces the family within a
> second; unloaded, the family stops; on V5 it cannot run, and nothing
> appears. One box, one night. Every number below is read from files under
> (local workstation capture) (README there; raw logs never
> enter git). Times are UTC+8.

## Question

The Lead asked for three facts from one night on one box:

1. Does V5 have the family?
2. Does the pure vendor firmware have it? It was assumed to live in vendor
   components, and that had never been tested without V4's own overlay.
3. What is the root cause?

## Method

**One box, one night, in this order.** V5 warm (canaries, uptime 67-92 min);
`to_stock.py` (both slots RP0103); the pure-stock window after a cold boot by
the mains socket; on the same stock boot, one variable - `insmod` / `rmmod`
of V4's module; `to_v5.py` (both slots `5.0.0-alpha.43.dev.5` again, other
slot captured first); V5 cold, the full kit from uptime 244 s. Each visit
held the device lock; each power cycle was announced; the stock rootfs was
never written.

**Instruments.** V4's in-service canary `scanary_ro_v25` is kept as the
reference detector (an external record is a `HIT_*` line with `inj=0`; a clean
negative closes as `appear == probe_ok + 3` with `probe_bad == 0`). Three
probes were written tonight because the canary cannot say *where* bytes come
from:

| probe | does | a positive means |
|---|---|---|
| `fpleak3 SECONDS 9` | set v0..v31 to a pattern, one UDP `sendto`, read them back | the kernel lost FP state across a syscall |
| `vmemcpy SECONDS CPU SPIN` | `ldp q0,q1` / integer-only spin / `stp q0,q1`: no syscall, no call between load and store; then use the two pointers in the copy | a changed copy can only come from code that ran on this CPU in interrupt context and used the vector registers; per CPU it counts the events |
| `pagescan` | own pages watched block by block, with page age and frame | bytes appearing in a process's pages (the stale-DMA idea) |

Victims: printf-heavy `awk` at full speed (V4's static busybox and the
firmware's own) and a paced loop; on stock a `core_pattern` wrapper that
keeps each core's first 8 KiB (registers at the fault) and a 64 KiB stack
window, then hands the whole stream to AEE. Stimuli: the ug1 UDP flood (3 x
800 pps), an HTTP hammer, forwarded downloads, and a **ping flood** - every
echo reply is generated in softirq context, i.e. an egress packet made while
some other task is current.

## Evidence

### 1. What V4 ran: its own module, on every boot

Two of V4's scripts load it on every boot - `gw/v3_rc10.extend.sh` (rendered
to `/data/gw/rc19.sh`) and `gw/dial_5g.sh` - with `insmod /data/gw/v3_fix.ko
wan_if= ttl_mode=1 unhook=1`. The module (md5 `dfa66b4c…`, vermagic
`5.15.134`) registers a
netfilter hook, `ttl_fix_fn`: TTL+1 on every IPv4 egress packet (`wan_if=`
is all interfaces), zero the checksum, recompute it. V4's repository dates
it: the artifact entered the tree on 2026-10-04 but was corrupt, and commit
`b8812b7` (2026-10-18 17:00) records that "every boot's `insmod v3_fix.ko`"
had been "failing silently with `Invalid ELF section hdr`" until it was
rebuilt that day - and that the same commit widened `wan_if` from one
interface to all egress. The box's own AEE ledger agrees to the hour
(`analysis/aee-ne-per-day.txt`): 1-16 exceptions a day from 2026-10-05 to
10-17, then on 10-18 none until the 17:00 hour and 31 before midnight, 103
the next day, 25-132 a day after. V4 read this file once: its own-code
audit of 2026-11-04 (`lg6151m-public/docs/review/U-C1_LOCAL_AUDIT_2026-11-04.md`,
candidate C-6) asked who could write a 32-byte record into another process's
address space, found that the module writes only the skb, and cleared it.
That was the right answer to that question: nothing in the C source writes
user memory, and nothing in it shows a vector register - the compiler
vectorised the loop; the module was compiled by `zig cc` directly, with no
`-mgeneral-regs-only` (`FINDINGS.md` section 31). No SIGSEGV document
names the module after that.

The checksum, from `objdump -dr -j .text` (`analysis/v3_fix.ko.text.dis`;
`ttl_fix_fn` is 460 bytes, the whole module has three functions and no
reference to `kernel_neon_begin`, `may_use_simd` or any fpsimd symbol):

```
 10c: strb  w10, [x8, #8]        ; iph->ttl
 110: strh  wzr, [x8, #10]       ; iph->check = 0
 138: movi  v0.2d, #0
 150: ldr   d1, [x14], #8        ; 8 bytes = 4 little-endian halfwords
 154: subs  x13, x13, #0x4
 158: uaddw v0.4s, v0.4s, v1.4h  ; four 32-bit lanes of sums
 15c: b.ne  150                  ; two turns for a 20-byte header: bytes 0-15
 160: addv  s0, v0.4s            ; 32-bit sum in v0's low half, the rest zero
 168: fmov  w12, s0
 170: ldrh  w11, [x10], #2       ; scalar tail: bytes 16-19
 ...  fold, complement, strh iph->check
```

### 2. The record, decoded

The kernel saves a task's FP state only when it is about to use the vector
registers itself (`kernel_neon_begin()`), or at a context switch. This code
uses them and does not, so after every hook run the current task's v0 and v1
hold the hook's last values. A victim that then stores q0/q1 - a variadic
prologue, a 32-byte struct copy - writes a 32-byte record:

| word | value | in the record V4 saw |
|---|---|---|
| w0 | sum of the header's first 16 bytes as little-endian halfwords, 17 bits | "the small integer" fault address |
| w1 | 0 (`addv` zeroes the upper half) | 0 |
| w2 low 32 | header bytes 8-11: TTL, protocol, flags, checksum (0) | V4's "len": 1601, 321, 1664, 4417 = TTL 65 or 128 with TCP, ICMP, UDP |
| w2 high 32 | header bytes 12-15, the source address, byte-reversed | V4's "ip": the box's own address |
| w3 | 0 (`ldr d1` zero-extends) | 0 |

Checked against every record of the night: the 171 canary appearances are
`0xff4e + byte-swapped IP id` (the constant is for an 84-byte ICMP reply from
the LAN address) except one; all 215 ledger fault addresses of that shape lie
in the same interval; the register test's successive values advance by 0x100,
one IP id per datagram.

### 3. One variable, four times (stock boot, uptime 2854-4169 s)

| phase | module | stimulus | register test (`fpleak3 9`) | canary, external | crashes |
|---|---|---|---|---|---|
| before | absent | own UDP sends | 0 of 264,541 | S4: 0 in 1800 s | 0 |
| **A** | `insmod` 03:08 | UDP flood 120 s, then ping flood 130 s | **239,417 of 239,417** | **149** (0 during the UDP flood) | **138** in 130 s |
| **B** | `rmmod` 03:17 | ping flood 150 s | 0 of 266,438 | **0** | **0** (136,936 victim calls) |
| **A'** | `insmod` 03:22 | ping flood 150 s | **172,049 of 172,049** | **196** | **100** |
| after | `rmmod` 03:31 | ping flood 45 s | 0 of 158,376 | - | 0 |

Each window's `state.txt` records the module list at its start (182 modules
without, 183 with). The first crash of phase A is one second after the ping
flood begins; the 120 s of UDP flood before it, with the module loaded,
produced nothing (92,730 victim calls, 0 failures). An echo reply is the
difference: stock makes it in softirq context, while another task is
current on the receiving CPU.

### 4. Inside the victims (238 cores; `analysis/victim-crash-path.md`)

- 237 of 238 dying threads hold w2 in **v1**, 209 hold their fault address in
  **v0**'s low half: the fault address *is* the record's w0 (215 of 215 of
  that shape).
- 214 die in musl's `pop_arg` (`ldr x0,[x3]` / `ldrsw x0,[x3]`): AArch64's
  `va_list` is exactly 32 bytes (`__stack, __gr_top, __vr_top, __gr_offs,
  __vr_offs`), and every printf-family hop copies it through `ldp q0,q1` /
  `stp q0,q1` (`xasprintf` -> `vasprintf` -> `vsnprintf` -> `vfprintf` ->
  `pop_arg`). With the record in it, `__stack` is the checksum and
  `__gr_offs` is 0, which selects "read the next argument from `__stack`".
  The stack windows hold complete records at the computed slots (vfprintf's
  copy at sp+376, its twins at sp+768 and sp+1136; 214 windows, 508
  records, 419 of them above sp).
- 22 die with fault address 0x4: awk's 32-byte node gets the record, its
  `var` (offset 24) becomes the zero word, awk takes it for an array and
  `hash_clear(NULL)` loads `[0+4]`.
- The victims are not only the hammer: the vendor's own `mipc_submonitor`,
  `aee_aed`, and `process_check.sh`'s `pidof` died the same way.

### 5. Where the events are (`vmemcpy`, 90 s, pinned; module loaded; ping flood of 213,549 replies)

| cpu | iterations | copies changed | record |
|---|---|---|---|
| 1 (`eth-rx` interrupt) | 892,762 | **90,691** | ICMP reply |
| 0 / 2 / 3 | 1,345,999 / 1,347,171 / 1,374,052 | 34 / 32 / 34 | the box's own TCP |

About one event per echo reply on the CPU that receives, and on the others
only what the box itself transmits from softirq context (its TCP traffic,
0.4/s). Module removed, same flood: 0 of 3,571,752.

### 6. Pure stock: nothing

RP0103, cold boot 02:21, window 02:29-02:59 (uptime 472-2272 s), 182
modules, none of V4's. Canary 351,559 passes, 0 external; register test 0
mismatches in 346 M checks, every mode, in and out of a flood; `pagescan` 0
changed blocks through its last logged line (119 waves, about 127 MiB of
pages); 117,746 victim calls, 0 failures; paced loop 12,250, 0; AEE's
`db_history` unchanged at 1319 lines. Delivered: UDP flood 3 x 800 pps for
600 s, HTTP 300 requests/s for 240 s, a second flood with 48 MB of forwarded
downloads. The ping flood without the module is phase B above.

### 7. V5: nothing, twice

| window | boot | uptime | canary | `vmemcpy` x4 | `fpleak3 9` | other |
|---|---|---|---|---|---|---|
| v5-gA, 00:28-00:54 | warm | 67-92 min | 2 x 1500 s: 126,586 + 27,080 passes, 0 external | - | - | 2 x V4's `vam13`: 0 external; UDP flood 1.44 M packets delivered |
| v5-gB, 03:45-03:55 | cold (socket) | 244-844 s | 38,455 passes, `appear 22 = 19 + 3`, 0 external | 920,345 iterations, 0 | 826,068 idle + 761,983 under the ping flood, 0 | `pagescan` 0; 107,884 victim calls, 0 failures; paced loop 3,836, 0; 0 segfault lines in the kernel log |

v5-gB's stimuli: UDP flood 431,997 packets in 180 s; ping floods of 219,791
and 67,395 replies. The paced loop produced no file in v5-gA; v5-gB is its
evidence. V5 loads nine modules of its own (mt76 WiFi, spmi), none of V4's,
and a module built for `5.15.134` is refused by `6.18.44-v5`.

### 8. The V5 kernel and its 908 modules: no unprotected vector use

Static audit of the shipped kernel (`analysis/v5-kernel-simd-audit.md`):
every kernel C object is built with `-mgeneral-regs-only` except six
sanctioned ones (`xor-neon.c`, the RAID6 NEON files); the 62 functions with
computational vector instructions in `vmlinux` are all arm64 crypto cores or
xor/RAID6, reached only through `kernel_neon_begin()`; no MediaTek code uses
SIMD; there is no SVE. Three modules contain vector instructions (`xor-neon`,
`raid6_pq`, two guarded `ld1/st1` in `mlx5_core`); `mt7996e`, `mt76`,
`mac80211`, `cfg80211` contain none. In 6.18 `kernel_neon_begin()` is
`BUG_ON(!may_use_simd())`, so a caller in a forbidden context panics instead
of corrupting a task.

## Conclusion

**Root cause.** V4's `v3_fix.ko`, on every V4 boot since 2026-10-18, replaces
v0 and v1 of the interrupted task with the IPv4 header checksum state
whenever the box transmits an IPv4 packet. Victims write it themselves, with
their own vector stores, into their own 32-byte objects - a `va_list` most of
all - and fault on its first word. Nothing else is needed: no vendor
component, no storage path, no offload engine.

**Fact 1 - V5 does not have it.** Same box, cold and warm, with the probes
that count the mechanism itself rather than one payload shape: zero in 600 s
of cold-boot and 3,000 s of warm-boot canary time, zero in 1.59 M
send-and-read-backs, zero in 0.92 M interrupt-window copies under the flood
that produced 90,691 on stock in 90 s. The writer is a module V5 does not
ship and cannot load, and the kernel it does ship has no code of that class.
Boundaries: one board, one night; no WiFi client window; the canary's shape
rule is V4's; the cold window starts at uptime 244 s, not at zero.

**Fact 2 - the pure vendor firmware does not have it.** Thirty minutes after
a cold boot under the UDP flood that was V4's lever, an HTTP hammer and
forwarded downloads: zero, and AEE's own ledger did not grow; the ping flood
without the module is phase B. No WiFi client was available on either
firmware. The vendor image carries the family only when V4's module is
loaded into it, and then from the first second.

**What this re-reads in V4's record.** Each of V4's four constraints is the
module seen from outside: "lands on the live `va_list`, frame-relative,
while the victim never enters the kernel" (the victim's own prologue store,
fed by an interrupt); "needs the vendor kernel environment - a lab 6.18
kernel drew zero" (that lab kernel is V5's instrument kernel, with no
`rc19.sh`, and a `5.15.134` module could not load into it in any case);
"scales with data-plane traffic" (one hook run per transmitted packet, in
softirq for replied and forwarded traffic); "boot-phase gated" - a reading,
not measured tonight: most traffic answered in softirq context while most
victims run, early; "pinned to one CPU: zero" (consistent with a pin off
the receiving CPU: the other CPUs saw only the box's own softirq TCP
transmissions, 0.4/s against 1,200/s); the decoy never hit (only live
registers are touched). V4's audit had the file in hand on 2026-11-04 and
asked of it the wrong question. "Who writes to another process's memory?"
is answered correctly by the source: nobody. "Who uses the vector
registers in kernel context without the FP save?" is answered by four
instructions in the disassembly. The record itself said so - exactly 32
bytes, two of its four words zero - which is the shape of a register pair
after `addv s0` and `ldr d1`, not of a designed payload.

**For anyone who runs V4 again.** Compile kernel modules with
`-mgeneral-regs-only` (kbuild adds it on the V5 kernel; V4's module was
compiled by `zig cc` directly, so it never applied) and read the
disassembly for vector registers before loading; or wrap such code in
`kernel_neon_begin()`/`kernel_neon_end()`. The kernel's own
`ip_send_check()` was the whole job. `v3_steth.ko` only reads v0-v2 and
`healthdog.ko` has no vector instruction (both disassembled tonight).

## Open items

1. **Exceptions before 2026-10-18.** The box's AEE ledger has 1-16 a day
   from 2026-10-05 (and 18 on the firmware's first day, 2026-09-09), when
   the module still failed to load. They are not this family by
   construction; whether they are another real defect of V4's overlay, or
   of the vendor image on its first day, was not examined.
2. **One core is not the family**: the `sh victims.sh` crash with a
   stack-region fault address and no record in its registers (an unbounded
   scan of a stack buffer). Unexplained; one of 238.
3. **V4's `VERDICT.md` v3 is superseded** by this page. The V4 workspace is
   retired; its claims ledger, state and verdict pages were brought into
   line with this page at the Lead's request (2026-12-04).
4. **`tools/devkit/lk_console.py` `prepare()` left a stock box's raw shell
   without `/dev/null`** (the fix is PR #221): `mknod` ran before any tmpfs
   existed and the rootfs is read-only, so background jobs died ("can't open
   /dev/null") and nothing reported it. That cost four sessions tonight. The
   fix puts a tmpfs on `/dev` first, makes the nodes, and proves a background
   job runs; it has not yet run on the vendor kernel as a tool.
5. **A build-time guard is the Lead's call**: a check that no shipped `.ko`
   has vector instructions outside an allow-list (tonight's audit is a
   one-off script under the evidence directory).
6. **V5 has no coredump support** (`/proc/sys/kernel/core_pattern` does not
   exist), so V5's crash evidence is the kernel log and the health plane;
   [reliability.md](../reference/reliability.md) R1.5 (an image-side NE
   ledger) remains open.
7. Side observation, resolved the next day: for the first ~130 s after the
   cold boot V5's system clock read the uptime (`date +%s` = 58 at uptime
   58). It was not reading the uptime: the board's RTC restarts at
   power-on, the boot clock is 1970, and `v5timed` steps it once the bearer
   is up and a server answers
   ([time-service](../reference/time-service.md)). Until then the seconds
   since 1970 are the seconds since boot, by design. Not a defect.
8. Retraction of a statement made during this session: "V5 has an RX storm
   of 523M packets" was a misread of `/proc/net/dev`'s byte column. There is
   no storm.
9. Session note, resolved the next day - and a hardening item: `v5health`
   typed bare over SSH did not return. It is the resident plane, which runs
   until SIGTERM; the query is `v5health --once` or the file
   `/run/v5/health.json` ([gui-access](../runbooks/gui-access.md)). The
   tool does not refuse a second instance, and a second one is not
   harmless. A probe of the beta-must round started one on 2026-12-03; it
   lived about 3.5 minutes and **requested one restart of dropbear**
   (`v5super`, 23:23:50). It was stopped under the lock at 23:27:01, and
   exactly one `v5health` was left ((local workstation capture):
   `dev5-verify-5.txt`, `cleanup-duplicate-health.txt`). The ledger pulled
   that night (`survey/incidents.tsv.pull`) shows one plane start per boot
   over 27 boots, but it cannot show a bare copy - that one writes to its
   default ledger under `/run`. The guard belongs in `v5health`: a second
   instance should refuse to start, or run without the restart verb.
