# The image's tc could not shape anything: a static build's empty module registry

The capability inventory said row 39 was "absent: no tc, no shaping". The kernel
said otherwise, and so did the image's file list: `/sbin/tc` was there,
iproute2 6.18.0, and `6.18.44-v5` carries `CONFIG_NET_SCH_HTB=y`. The gap was
between them, and it was a build defect that had been invisible because nothing
had ever asked tc to do anything but print a kind.

## 1. The question and the method

Question: can this box shape egress at all? Method: read-only probes on the
device (2026-11-20), then one controlled add/remove on the spare guest bridge,
then the same add/remove through the new `v5qos` on `eth0` with a transfer
measuring the difference. No image was built for this; the artifact was a
`/data` binary under the device lock.

## 2. What the box answered

```
# the kernel has the scheduler
cat /proc/config.gz | gunzip | grep CONFIG_NET_SCH_HTB     -> CONFIG_NET_SCH_HTB=y
grep htb_qdisc_ops /proc/kallsyms                          -> ffffffc0816ad6a0 d htb_qdisc_ops

# the tool does not know it
tc qdisc add dev br-guest root handle 1: htb default 1
  Unknown qdisc "htb", hence option "default" is unparsable       (rc=1)
tc qdisc add dev br-guest root handle 1: htb
  RTNETLINK answers: Invalid argument                            (rc=2)
tc qdisc add dev br-guest root fq_codel                          (no options: accepted)
tc qdisc show dev br-guest
  qdisc fq_codel 8001: root refcnt 2 [Unknown qdisc, optlen=64]
tc -j qdisc show dev eth0
  [{"kind":"mq",...,"options":{}},{"kind":"fq_codel",...,"options":{[Unknown qdisc, optlen=64] }}]
```

The two errors are the whole story: with options, iproute2's own parser prints
`Unknown qdisc "htb", hence option "default" is unparsable` (tc.c's
`parse_noqopt`, the fallback for a kind it does not know); without options it
sends the bare name and the kernel's `htb_init` answers `EINVAL` because tc
never built `TCA_HTB_INIT`. And `-j` is not even valid JSON here: the printer
writes `[Unknown qdisc, optlen=N]` into the options object for any kind it
cannot decode.

## 3. Root cause

iproute2's `tc` resolves every qdisc, class, filter and ematch module through
`dlsym(dlopen(NULL), "<id>_qdisc_util")` (`src/tc/tc.c`, `get_qdisc_kind`).
Two independent things made that always fail in this build:

1. **`LDFLAGS=-static` on the make command line** replaced the Makefile's
   `LDFLAGS += -Wl,-export-dynamic`, so the final link exported nothing:
   `readelf --dyn-syms /sbin/tc | grep -c _qdisc_util` -> `0`;
2. **musl has no `dlopen` in a static link at all**, so even after the symbols
   are exported the lookup has no loader to resolve against.

The first was a coincidence of the build script; the second is a property of
musl. Relinking the same tree *static* with `-Wl,--export-dynamic` produced a
binary with 33 `_qdisc_util` entries and it **still** failed on the box - the
decisive experiment that separates the two causes.

## 4. Fix

`tools/build/iproute2_build.sh` relinks `tc` alone as a **dynamic**
executable with `-Wl,--export-dynamic` after the static build, and refuses to
stage a binary that (a) has no `program interpreter`, (b) exports no
`_qdisc_util`, or (c) exports no `htb_qdisc_util`. Every other staged binary
stays static, and the image already carries `/lib/ld-musl-aarch64.so.1` for
hostapd and nft - so the cost is one loader-dependent tool, and nothing in the
boot path runs tc. Measures:

```
readelf --dyn-syms tc | grep -c _qdisc_util                  -> 33
tc qdisc add dev br-guest root handle 1: htb default 1       -> rc=0
tc class add dev br-guest parent 1: classid 1:1 htb rate 8000kbit ... -> rc=0
tc qdisc show dev br-guest
  qdisc htb 1: root refcnt 2 r2q 10 default 0x1 direct_qlen 1000
  qdisc fq_codel 10: parent 1:1 limit 1024p ... target 5ms interval 100ms
class htb 1:1 root leaf 10: prio 0 rate 8Mbit ceil 8Mbit burst 15140b cburst 15140b
```

`strip --strip-unneeded` keeps the registry on a dynamic binary (33 -> 33), so
the staging's strip step needs no special case; the guard reads the **staged**
file, after stripping, which is what ships.

## 5. What this changes

- [ADR-0031](../archive/adr/0031-egress-shaping.md) can now say "tc is the encoder" and
  mean it; `v5qos` reads the kernel through `tc -o`, which is text and carries
  kind/handle/parent whatever the encoder can decode.
- Any future use of tc's option surface on this image - netem, tbf, filters -
  was impossible before this change, and is possible now. That includes the
  per-client shaping row 39 names as its next step, which still needs a
  classifier in the kernel (`CONFIG_NET_CLS_FW`) and marks written by
  `v5nft`.
- The lesson is the one `dev-loop` keeps repeating: a tool that "is in the
  image" is not a capability. The file existed, the kernel supported it, and
  the pair still could not shape a packet.

Evidence (untracked): (local workstation capture).
