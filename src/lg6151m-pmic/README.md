# lg6151m-pmic - read-only SPMI peeks at the board's power chips

`mt6361-peek` is a **read-only** kernel module. It binds the `mediatek,mt6361`
SPMI device, reads the enable register of every buck and LDO plus the three
selector registers the modem wants, and prints the block to `dmesg`. It never
writes a register.

It exists because the register map in
[docs/reference/mt6361-regulator.md](../../docs/reference/mt6361-regulator.md)
was recovered statically from the vendor kernel Image, and a recovered map is
only worth something once hardware agrees with it. This module is how the
agreement was checked.

## mt6685-peek: the RTC block

`mt6685-peek` is the same shape for the MT6685 companion chip at SPMI USID 9.
It binds the live DT's `mediatek,mt6685` device, reads 64 bytes at the RTC
block (`0x580`) one byte at a time and prints them, decoding only the fields
the first runs saw move (seconds at block `+0x12`, minutes at `+0x14` - binary,
not BCD). It never writes and never registers an RTC. The measurement and its
verdict are summarized in [mt6990-errata.md](../../docs/hardware/mt6990-errata.md).

## mt6361-keys-peek: PWRKEY and RESETB

`mt6361-keys-peek` reads the MT6361's key registers (`0x0c0`, `0x20c`,
`0x202`-`0x205`, `0x000`) and, with `poll_ms=N`, watches `0x0c0` bit 4 for N
ms and prints each change. It is how the case's POWER key was tied to the
`PWRKEY` pin and how the PMIC's own 8.2 s cut was measured
(legacy ADR-0044). Read only, like the others.

## mt6361-pwrkey: the POWER key as KEY_POWER

`mt6361-pwrkey` is the one module here that is a driver and not a peek: it
polls bit 4 of `0x0c0` every 20 ms and reports `KEY_POWER` to user space,
where `lg6151m-keyd` decides what a press means. It is still **read-only** - one
SPMI byte read per poll, no interrupt requested, no register written - and
it must stay that way: the PMIC's mode and time registers are the
preloader's, and their meaning is unknown.

In V6 (Batch 4, `6.0.0-alpha.12.dev.6`), the in-tree `mt6361-pwrkey` binds the
DT `keys` child (`mediatek,mt6361-keys`) populated by the minimal
`mt6361-core` SPMI MFD parent driver (`mediatek,mt6361`), accessing the parent
SPMI device alongside `mt6361-regulator` (`LDO27`/`vusb` only). This source
copy stays byte-identical to
`openwrt/target/mt6990/files-6.18/drivers/input/misc/mt6361-pwrkey.c` and
strictly read-only. Because `mt6361-core` claims `mediatek,mt6361`, unbind it
before loading the standalone peek modules.

## Why a module and not an in-tree driver

The MT6990 SPMI master needs two things this tree does not have: a compatible
entry (`mediatek,mt6990-spmi`) and a clock provider for
`mediatek,mt6990-vlp_cksys`. The first is a small patch
([openwrt/target/mt6990/patches-6.18/9815-spmi-mtk-pmif-mt6990.patch](../../openwrt/target/mt6990/patches-6.18/9815-spmi-mtk-pmif-mt6990.patch));
the second does not exist, so the driver is built as a module and loaded by
hand. A module can be removed when it misbehaves; a built-in probe cannot.

## Build

    tools/build/pmic_module_build.sh --src <linux tree> --out <dir>
    tools/build/pmic_module_build.sh --src <linux tree> --obj <build dir> --out <dir>

The kernel tree must already be configured and built with
`CONFIG_SPMI=m` / `CONFIG_SPMI_MTK_PMIF=m` from
[40-modem.conf](../../configs/kernel/fragments/40-modem.conf). `--obj` is
for a kernel built with `O=<build dir>` (the g19 image's tree on the lab
host: `/root/v5-kernel-g19` with `/root/v5-kbuild-g19`); the modules must be
built against the build that produced the running `Image`, or `insmod`
refuses them.

## Load

    insmod spmi.ko
    insmod spmi-devres.ko        # devm_spmi_controller_alloc lives here
    insmod spmi-mtk-pmif.ko      # "probe of 12804000.spmi returned 0"
    insmod mt6361-peek.ko        # prints the rail block at USID 4
    insmod mt6685-peek.ko        # prints the RTC block at USID 9
    insmod mt6361-pwrkey.ko      # input: mt6361-pwrkey as .../input/inputN (KEY_POWER)

Reload a peek module to take a fresh snapshot. A read timeout means the PMIF
clocks were not running; the driver polls with a 10 ms bound, so it returns
an error instead of hanging.

## What it is not

It is not a regulator driver: nothing here enables, disables or re-volts a
rail, and it must stay that way until someone writes the real driver with the
selector ranges recovered per rail; see [mt6361-regulator.md](../../docs/reference/mt6361-regulator.md).
