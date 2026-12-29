# MT6361 regulator map (recovered) and the modem RF rails

> This page exists because the modem's RF supply is controlled by a PMIC V5 has
> no driver for, and the register map had to be recovered from the vendor
> kernel. It records what is known, how it was established, and the parts that
> are still guesses. The modem chain that consumes these rails is
> p5-modem.md; the board facts are
> board-facts.md.

## 1. Why the MT6361 matters

The V5 kernel's own CCCI driver asks for three regulators every time it powers
the modem up (`drivers/misc/mediatek/eccci/platform/md_sys1_platform.c`,
`md_reg_table[]`, the `_CTRL_PLANE_GEN98_` branch):

| order | rail | voltage | note in the driver |
|---:|---|---:|---|
| 1 | `cpu` | 800 mV | BUCK6 on the MT6361, **not** the application CPU supply |
| 2 | `vsram_modem` | 800 mV | taken 2 ms after `cpu` ("Vmodem->2ms->Vsram_md") |
| 3 | `vrfdig` | 725 mV | the RF digital rail |

On V5 the lookup returns `-ENODEV` and the driver logs
`optional regulator(vsram_modem) absent, skip` at every modem power-on — not at
boot, which is why a device that never powered the modem carries no such line. The modem still
boots to `md1:4`, so these rails are not required for the modem *core*; they are
the supply of its RF section, and nothing else in userspace can turn them on.

## 2. Where the rails are

All three are on the **MT6361 at SPMI USID 4** (`spmi@12804000`,
`mt6361@4`, `mediatek,mt6361-regulator`). The device tree in this tree declares
8 bucks and 29 LDOs there — the part has no LDO20 — and the three the modem
wants are:

| rail | DTS name | type | enable reg | enable mask | vsel reg | vsel mask | vsel-on reg | vsel-on bit |
|---|---|---|---:|---:|---:|---:|---:|---:|
| BUCK6 | `cpu` | buck | `0x0441` | `0x01` | `0x0232` | `0xff` | `0x0226` | `0x20` |
| BUCK8 | `vrfdig` | buck | `0x04a1` | `0x01` | `0x0230` | `0xff` | `0x0226` | `0x80` |
| LDO19 | `vsram_modem` | ldo | `0x0764` | `0x01` | `0x023a` | `0x7f` | `0x0229` | `0x04` |

The same map covers the rest of the part, and the regularities are what make it
trustworthy rather than a one-off fit:

- **LDO n** (n = 1..30): enable `0x0504 + 0x20*(n-1)` mask `0x01`; update
  register `0x0500 + 0x20*(n-1)` bit `0x02`; plain LDOs programme the
  selector inline at `0x050e + 0x20*(n-1)`.
- **BUCK n**: enable registers walk `0x0311`, `0x0351`, `0x0391`, `0x03d1`,
  `0x0411` (+0x40) then `0x0441`, `0x0471`, `0x04a1` (+0x30).
- **SRAM and RF rails** (LDO10 `vsram_proc`, LDO18 `vsram_digrf`,
  LDO19 `vsram_modem`, LDO21..LDO23, and every buck) take their selector from
  the shared `0x0230`..`0x023c` block and require a separate *vsel-on* bit in
  `0x0226`/`0x0229` before the selector takes effect.
- **LDO7 `vio075`** is the one plain LDO with a 7-bit selector
  (`0x05ce`, mask `0x0f07`) instead of the 4-bit-and-flag pattern of its
  neighbours.

Voltage encoding is only partly recovered: LDO19's `linear_ranges` resolves to
`(min_uV 400000, min_sel 0, max_sel 127, uV_step 6250)`, so 800 mV is selector
**64**. The buck ramps were not extracted.

## 3. How this was established

The vendor kernel Image on p39 (`_local/work/vendor/vendor_kernel.Image`,
SHA-256 `732f5a46…78561e`) has no symbols. The driver was found by string
archaeology and then read through the relocation table:

1. rail-name strings sit next to `drivers/regulator/mt6361-regulator.c` and the
   `[name:mt6361_regulator&]` log prefixes;
2. every absolute pointer is materialised by an `R_AARCH64_RELATIVE` triple, so
   resolving the triples whose addend is a rail name gives the address of that
   rail's `struct regulator_desc`;
3. field offsets come from the driver code (`0x3cbe24` enable/shape,
   `0x3cc048` mode/update, `0x3cbf30`/`0x3cbf90` voltage get/set), not from
   guesswork;
4. the cross-check is the device tree: the recovered windows (128 steps for the
   SRAM rails, 255 for bucks) match the voltage windows the DTS declares for the
   same rails.

That is **one static source, reproduced twice** (the table and the code agree,
and the pattern holds across all 37 rails). It is not a measurement of the part.
The reproduction script and the full dump live in
(local workstation capture).

## 4. What the part actually says (2026-11-10, on hardware)

The bus was brought up and the table was read back; both are tracked:

- [openwrt/target/mt6990/patches-6.18/9815-spmi-mtk-pmif-mt6990.patch](../../openwrt/target/mt6990/patches-6.18/9815-spmi-mtk-pmif-mt6990.patch)
  matches `mediatek,mt6990-spmi` (mt8195 register tables, cross-checked against
  the vendor kernel's own) and requires the two VLP PMIF clocks
  (`vlp_pmif_clk_mux`, `vlp_spmimst_m_clk_mux`) via per-SoC `pmif_data` and
  `devm_clk_bulk_get()`.
- `configs/kernel/fragments/40-modem.conf`
  enables `CONFIG_SPMI=m` and `CONFIG_SPMI_MTK_PMIF=m`, so nothing has to be
  flashed to try it.
- [src/v5pmic](../../src/lg6151m-pmic/README.md) is the read-only probe that prints
  every enable register and the three modem selectors.

Result: the controller probes, the MT6361 answers on USID 4, and the recovered
map holds - every register read back the value the table predicts, including
`0x023a = 0x40`, exactly the 800 mV selector of the LDO19 linear range.

**The rails are the modem's, not the kernel's.** Measured across a CFUN cycle:

| register | rail | modem down | after boot, RF idle | after `AT+CFUN=0` -> `1` |
|---|---|---:|---:|---:|
| `0x0441` | BUCK6 `cpu` | 0x03 | 0x00 | 0x03 |
| `0x04a1` | BUCK8 `vrfdig` | 0x03 | 0x0f | 0x03 |
| `0x0664` | LDO11 `vrf13` | 0x03 | 0x00 | 0x03 |
| `0x0704` | LDO16 `vrf09` | 0x03 | 0x00 | 0x03 |
| `0x0764` | LDO19 `vsram_modem` | 0x03 | 0x03 | 0x03 |

So the failed `md_reg_table` lookup in the kernel leaves nothing unpowered: the
MD drives these rails itself, and they follow its functional level. That
retires the "unpowered RF section" explanation for `+CSQ: 99,99`; the evidence
and the remaining explanations are in
p5-modem.md.

## 5. Current driver state and still open

1. **Minimal MFD + `LDO27` (`vusb`) regulator (Batch 4, `6.0.0-alpha.12.dev.6`).**
   `mt6361-core` (`drivers/mfd/mt6361-core.c`) binds `mediatek,mt6361` at
   USID 4 and populates its DT children for `mt6361-pwrkey`
   (`mediatek,mt6361-keys`, read-only `0x0c0` bit 4 per ADR-0044) and
   `mt6361-regulator` (`mediatek,mt6361-regulator`, exposing only `LDO27`
   `vusb` enable control at `0x0864` bit 0 with read-only 3.3 V voltage).
   Modem-firmware-owned rails (`BUCK6`, `BUCK8`, `LDO19`) remain intentionally
   unclaimed so Linux never contends with modem firmware.
2. **Selector ranges are only partly recovered.** LDO19's linear range is known
   (0.4 V + n * 6.25 mV, 128 steps); the buck ramps were not extracted. Voltage
   writes remain unattempted until a rail's selector is verified twice.
3. **Only `LDO27` enable bit (`0x0864` bit 0) is managed.** `mt6361-regulator`
   skips writing if firmware already enabled `LDO27` (`val=0x03` observed live);
   no other MT6361 register is written.
