# P1 Skeleton Build
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/runbooks/p1-build.md`; see [what `docs/archive/` means](../README.md).

> Host-side only. This runbook does not touch a device and does not authorize
> a p25/p26/p1 write.
>
> **For a release or dev image, use [image-build.md](../../runbooks/image-build.md)** - one
> command, every stage, the input check first. This page stays as the P1
> skeleton's own recipe: building the *base* rootfs and the first kernel from
> the external trees, which the image tool takes as its inputs.

## 1. Inputs

| Input | Location | Notes |
|---|---|---|
| BusyBox source | external `_local/build/bb` | 1.36.1; not in git |
| Kernel source | derived by `tools/build/kernel_base.py` and `kernel_generation.py` | the registered base under `_local/sources/`, the board DT of git and `patches/kernel/`; [kernel-build-governance.md](../../reference/kernel-build-governance.md) |
| musl cross | `_local/toolchains/aarch64-linux-musl-cross` or WSL path | aarch64 |
| qemu-user-static | WSL `qemu-aarch64-static` | applet enumeration |
| squashfs-tools | WSL `mksquashfs` | rootfs image |

The source trees are pinned by [sources.lock](../../../sources.lock); they are
never committed.

## 2. Kernel config

```bash
python3 tools/build/config_merge.py \
  --base configs/kernel/base-6.18.44.config \
  --profile configs/kernel/profiles/field.conf \
  --out _local/build/kernel-field.config --verify
```

One profile boots this device ([ADR-0041](../../adr/0041-g18-one-field-profile.md)).
The update kernel uses the same profile; it differs by the initramfs, and a
size-constrained build adds `81-nodebug.conf` as a trim layer.

Then resolve with the target kernel tree. `kernel_build.sh` does this for
its build directory; by hand it is: the build tree must carry `.config`
itself, so do not point `KCONFIG_CONFIG` outside `O=`.

```bash
mkdir -p /root/v5/kbuild/<gen>
cp _local/build/kernel-field.config /root/v5/kbuild/<gen>/.config
make -C /root/v5/kernel/<gen> O=/root/v5/kbuild/<gen> ARCH=arm64 \
  CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
python3 tools/build/config_resolved.py \
  --requested configs/kernel/profiles/field.conf \
  --resolved /root/v5/kbuild/<gen>/.config
```

The last command is the gate `kernel_build.sh` runs between `olddefconfig` and
the build: every requested `=y`/`=m` has to survive, or the build stops. A
line that disappears is a missing dependency or a symbol that no longer
exists - not a boot surprise.

`45-carried-modules.conf` is the one generated fragment (832 modules and 147
switches, [ADR-0041](../../adr/0041-g18-one-field-profile.md)). It is the OpenWrt
fork's module set resolved against this profile, and it is regenerated, not
hand-edited:

```bash
python3 tools/build/kmod_carry.py emit   --openwrt /root/lab-kernel/openwrt-mt6990-lg6851f --src /root/v5-kernel   --resolved _local/build/kernel-field-resolved.config   --exclude configs/kernel/carry-exclusions.conf   --skip configs/kernel/fragments/10-base.conf ...   --out _local/build/carry-candidate.conf
# then merge, olddefconfig, and
python3 tools/build/kmod_carry.py classify   --candidate _local/build/carry-candidate.conf   --resolved _local/build/kernel-field-resolved.config   --out configs/kernel/fragments/45-carried-modules.conf
```

`classify` keeps only what survived `olddefconfig`, so the gate is green for the
file it writes. The recorded run is
(local workstation capture).

### 2.1 The host build needs the ARM reloc shim on this tree

`scripts/mod/modpost.c` uses the modern ARM32 relocation names
(`R_ARM_MOVW_ABS_NC` and friends), but the source also carries a 2012 glibc
`elf.h` at `scripts/mod/elf.h` - the Apple/Cygwin fallback - and kbuild puts
`-I scripts/mod` ahead of the system headers, so `<elf.h>` resolves to that
2012 copy and the file stops compiling:

    scripts/mod/modpost.c:1191:14: error: 'R_ARM_MOVW_ABS_NC' undeclared

Nothing skips it: `make -o`, touching the object and `prepare0`'s FORCE rule
all lose. Every kernel build on this tree therefore passes the shim, which is
a **host tool** flag and leaves the image untouched:

```bash
make -C "$SRC" O="$BUILD" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
  HOSTCFLAGS="-include $PWD/tools/build/host_elf_relocs.h" Image
```

[host_elf_relocs.h](../../../tools/build/host_elf_relocs.h) defines the eight
names with the values `/usr/include/elf.h` gives them and nothing else.
Measured 2026-11-20: without it the build stops 40 s in, with it the same tree
rebuilt `Image` in 109 s (config change only, so it was incremental).
`kernel_build.sh` does not pass the shim, and the tree builds without it
(2026-11-27, 2026-11-29); the paragraph stays as the record of that day.

## 3. Kernel build

A kernel is built from a generation tree, and only from one
([ADR-0046](../../adr/0046-kernel-build-proves-its-source.md)). `prepare` cuts
the tree from a clean `HEAD` - the registered base, the board DT of git and
the series at fuzz 0 - and leaves it read-only. `kernel_build.sh` then
proves the tree, the label, the toolchain and the build directory before
the first `make`, takes the clock from the tree's commit, and writes
`kernel-build.json` beside its outputs:

```bash
python3 tools/build/kernel_generation.py prepare --gen g<N>
bash tools/build/kernel_build.sh --src /root/v5/kernel/g<N> --gen g<N> \
  --out $PWD/_local/build/p1/kernel --config $PWD/_local/build/kernel-field.config \
  --profile configs/kernel/profiles/field.conf --build /root/v5/kbuild/g<N>
```

The tree lives under `/root/v5/kernel/` and the build directory under
`/root/v5/kbuild/`, on the WSL ext4 disk. There is no `--mrproper`: the tool
never writes to a tree. In an image build the `kernel` stage of
[`image_build.py`](../../../tools/build/image_build.py) runs all of this
([image-build.md](../../runbooks/image-build.md)); the refusals and the records are
[kernel-build-governance.md](../../reference/kernel-build-governance.md).

### 3.0 The module set the image ships must close

`CONFIG_MODVERSIONS` is off, so a shipped `.ko` that needs a symbol nothing in
the kernel or in the same shipped set provides fails at `modprobe`, not at
build. g18's first flash paid for that: the carry layer made `RFKILL_FULL` a
module, `cfg80211.ko` needed seven `rfkill_*` symbols and no `rfkill.ko` was in
the image, so `mt7996e` never loaded. The check is one command, run after the
kernel build and before the image is packed:

```bash
python3 tools/build/module_closure.py   --symvers _local/build/<gen>/archive/Module.symvers   --modules _local/build/source-built-wifi/wifi-modules-<gen>
```

It prints every symbol the set cannot resolve and exits 1. The durable answer to
a hole is the profile, not the image: a core that the shipped set links against
belongs in a fragment as `=y` (as `CONFIG_RFKILL_FULL` now is in
`30-wifi.conf`), which also stops the carry generator from asking for it again.

### 3.1 The board DT comes from git

The tree has to carry the board DT from
[board/lg6151m](../../../board/lg6151m/README.md) before it is built: it is a
tracked file, not a patch ([ADR-0023](../../adr/0023-board-dts-in-git.md)).
`kernel_generation.py prepare` installs it, checks its pin, and applies
`patches/kernel/` at fuzz 0 in name order; `kernel_generation.py verify`
runs the same checks before every build. There is no hand recipe to keep in
step with them.

A patch that no longer applies is a stop, not a warning: `prepare` refuses
it, and a `.rej` left in a tree means the DT and `patches/kernel/` have
drifted apart. The host-side guard is
[test_board_dts.py](../../../tests/unit/test_board_dts.py), which composes the same
file from the same patches and compares it to the hash the g18 kernel is built
from; [test_kernel_patches.py](../../../tests/unit/test_kernel_patches.py) parses
every patch in the series and fails on absolute paths, CRLF or a hunk whose
`@@` counts do not match its body - the three ways the series had stopped
applying on 2026-11-24.

Since that date the whole series applies with plain `-p1`. A tree `prepare`
made from the registered base rebuilt g19's DTB byte for byte and its
`Image` but for its two build-id notes (2026-11-29;
[kernel-build-governance.md](../../reference/kernel-build-governance.md),
section 9.3): `kernel_repro.py compare` is how that is said.

The first P1.3 build produced `Image` 26,236,936 bytes and DTB 120,503
bytes; it still carried the lab initramfs. The first-boot rebuild disables
that initramfs and produces `Image` 24,467,464 bytes / DTB 120,555 bytes;
see P1.3 report (pre-beta archive) and the
first boot report (pre-beta archive).

## 4. BusyBox

```bash
SRC=/path/to/busybox-1.36.1 \
OUT=$PWD/_local/build/busybox-p1 \
CC=aarch64-linux-musl-gcc \
STRIP=aarch64-linux-musl-strip \
QEMU=qemu-aarch64-static \
sh tools/build/busybox_build.sh
```

The fragment is [configs/busybox/full.fragment](../../../configs/busybox/full.fragment).
It starts from `allyesconfig` and pins the deliberate V5 choices. The current
build produces a static aarch64 BusyBox with **417 applets** - the full set
minus `ip`, which iproute2 owns since 2026-11-18 (the fragment comment is the
record). Incompatible
allyesconfig options (SELinux, GNU-regex `EXTRA_COMPAT`, inetd/RPC, tc/CBQ,
sanitizers, obsolete devfsd) are disabled in the fragment, not patched in
source.

## 5. Services and rootfs

```bash
CC=aarch64-linux-musl-gcc OUT=$PWD/_local/build/p1/bin \
  sh tools/build/build_services.sh

python3 tools/build/rootfs.py \
  --busybox _local/build/busybox-p1 \
  --applet-list _local/build/busybox-p1.links \
  --v5state _local/build/p1/bin/v5state \
  --v5logd _local/build/p1/bin/v5logd \
  --out _local/build/rootfs-dev \
  --squashfs _local/build/rootfs-dev.squashfs --force
```

The rootfs builder enforces the 128 MiB budget with a 10% margin and writes
`etc/v5/build.json` with input SHA-256 values. The P1 tree is about 2.3 MiB;
the squashfs is about 0.75 MiB in the current build.

## 6. Gate

```bash
python3 tools/devkit/p26_gate.py --root _local/build/rootfs-dev
python3 tools/devkit/p26_gate.py --image _local/build/rootfs-dev.squashfs
```

Both must report all five checks PASS. This is a host-side gate check; it does
not replace the on-device gate in [recovery.md](../../runbooks/recovery.md).

## 7. Boot image

The source-controlled packer is [bootimg.py](../../../tools/build/bootimg.py);
the header values are in
[lg6151m-boot-v2.json](../../../configs/boot/lg6151m-boot-v2.json).

```bash
python3 tools/build/bootimg.py \
  --config configs/boot/lg6151m-boot-v2.json \
  --kernel _local/build/p1/kernel-v5/Image \
  --dtb _local/build/p1/kernel-v5/mt6990-fiberhome-lg6151m.dtb \
  --out _local/build/p1/boot-v5-unsigned.img \
  --report _local/build/p1/boot-v5-unsigned.json
```

The unsigned image is about 9.1 MiB. Signing with the MTK mt2737 test chain
produces the 32 MiB p25 image; the lab signer is external and the production
key ceremony is still open. The 2026-11-08 signed image SHA-256 is
`f89eae67...201f69d8`.

## 8. First device boot

The first boot succeeded on 2026-11-08. The kernel mounted p26 squashfs and
ran /init; the first rcS version aborted because it created /run/v5 and
/data/v5 before mounting /run and /data. The corrected rcS uses `set -u`,
mounts tmpfs and p46 first, and does not fail the boot on an optional mount.
See the first boot report (pre-beta archive).

## 9. Current boundaries

- `v5state` and `v5logd` are P1 prototypes, not the P2 service bus.
- The P1 rootfs uses BusyBox init. procd/dropbear integration is deliberately
  not claimed yet; OpenWrt package recipes are the next step.
- The V5 image boots but has no SSH; management is serial-only.
- Network reachability, P1.2 full DTS reconciliation, production signing,
  P1.6 hardware smoke, and P1.7 cold-boot repetition remain open.
- No device operation is part of this runbook; the first boot is recorded
  separately.

## 10. Never build with an in-tree .config (2026-11-10)

`tools/build/kernel_build.sh` takes the configuration as a parameter and copies
it into a disposable `O=` build directory. Doing a bare
`make -C <src> Image dtbs` instead picks up whatever `.config` happens to sit
in the source tree, and that file drifts: on 2026-11-10 it differed from the
released configuration in 127 options (no `CONFIG_LOCALVERSION="-v5"`, no USB
gadget, no namespaces, no netfilter). The resulting kernel booted but every
user-space process, including `/bin/sh`, died with SIGSEGV, and the box had to
be power-cycled by the operator.

Rules:

1. Always merge the profile first (`tools/build/config_merge.py`) and pass the
   merged file with `--config`.
2. Check the built Image before signing: `strings Image | grep -c '6.18.44-v5'`
   must be non-zero, and `arch/arm64/boot/Image` must be newer than the
   `--config` file.
3. A kernel that boots is not a kernel that runs user space: only the released
   configuration has been proven on this board.

### 10.1 Two kernel profiles exist - do not mix them

| profile | config | `CONFIG_INITRAMFS_SOURCE` | use |
|---|---|---|---|
| **release** (alpha.7) | `_local/build/p1/kernel-v5/config` (`37ab84e4...`) | `""` | anything that must boot the p26 rootfs and be usable |
| instrument | `_local/build/p1/kernel/config` (`e707f956...`), also the default in the source tree | `/root/lab-kernel/initramfs` | lab instrumentation only |

The instrument profile embeds the "LG6151M LAB KERNEL V3.1" initramfs. Its
`/init` runs `scanary --victim main --duration 1800 ...` for a **1800 s
window** before it starts an interactive shell. That experiment rewrites
process memory on purpose, so every program that starts during the window dies
with SIGSEGV and the console looks broken for ~30-50 minutes. On 2026-11-10 an
ethernet flight was built with the instrument profile by mistake and the
resulting "user space is dead" symptom was misread as a receive-path bug for
several hours. Check the two lines above before every flight.

## 11. Flash discipline for p25 (learned 2026-11-10)

LK hashes the **whole 32 MiB boot partition**. A signed boot image is
header+kernel+dtb+signature followed by zeros, so writing only the meaningful
prefix of a *new* image over a *different* older image leaves stale non-zero
bytes in the tail: the hash no longer matches, LK refuses slot A and boots the
vendor slot B instead, with no shell and no way back without a power cycle.

Rules:

1. Never write a prefix and reboot. Either write the full 32 MiB image, or
   write the prefix **and** zero the rest:
   `dd if=/dev/zero of=/dev/mmcblk0p25 bs=1024 seek=<prefix_kib> count=<tail_kib> conv=notrunc`.
2. Verify before rebooting:
   `sha256sum /dev/mmcblk0p25` must equal `sha256sum boot-*.img` (the local file).
3. `tools/devkit/serial_flash.py` implements both steps and refuses to reboot
   on mismatch; use it instead of hand-rolled `dd` sequences.
4. If LK already fell back to slot B: there is no software reboot path from the
   vendor firmware (no shell, `CONFIG_MAGIC_SYSRQ_SERIAL` is not built, the AT
   console does not answer on ttyS0). Arm
   `_local/work/p1-dsa/lk_rescue.py` and power-cycle: it traps LK, injects
   `init=/bin/sh`, boots, repairs p25 and reboots into slot A.
