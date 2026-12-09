// SPDX-License-Identifier: GPL-2.0
/*
 * mt6361-keys-peek - read-only look at the MT6361's PWRKEY and RESETB.
 *
 * The case's POWER key has one recorded candidate path: the PMIC's own
 * PWRKEY pin, which the vendor kernel's mt6361-keys driver exposed as
 * KEY_POWER.  The vendor Image carries no symbols, so the register numbers
 * were read out of that driver's code (2026-11-27,
 * _local/evidence/2026-11-27-power-key/):
 *
 *   0x0c0  bit 4   PWRKEY level (its handlers read it; 0 = pressed,
 *                  1 = released - its press handler logs "press = 1" when
 *                  the bit is clear)
 *   0x20c  bit 0   RESETB long-press trigger (read once in its probe)
 *   0x000  bits 0-3 RESETB long-press level
 *   0x202..0x205   the mode and time selects of both pins - the ones the
 *                  device tree's resetb_*_mode/tsel and pwrkey_sp/lp_tsel
 *                  and pwrkey_sp_mode properties are written to (bit
 *                  positions per that driver's table: resetb_sp_tsel 0x202
 *                  5:4, resetb_sp_mode 0x203 2:0, resetb_lp_tsel 0x203
 *                  6:4, resetb_lp_mode 0x204 3:2, pwrkey_sp_tsel 0x204
 *                  5:4, pwrkey_sp_mode 0x205 2:0, pwrkey_lp_tsel 0x205
 *                  6:4; the vendor driver writes no pwrkey_lp_mode)
 *
 * Read only: every access is one SPMI "extended register read long" of a
 * single byte.  Nothing here writes a register, requests an interrupt or
 * registers an input device.  With poll_ms=0 it prints one snapshot; with
 * poll_ms=N it then watches 0x0c0 and 0x20c for N ms and prints each change,
 * so a hand on the key can be told from the register.  insmod returns when
 * the poll ends.
 */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/of.h>
#include <linux/spmi.h>

struct keys_peek_reg {
	u16 reg;
	const char *what;
};

static const struct keys_peek_reg key_regs[] = {
	{ 0x0c0, "status   bit4 pwrkey level (0 pressed, 1 released)" },
	{ 0x0c2, "status" },
	{ 0x200, "key ctl" },
	{ 0x202, "key ctl   bits 5:4 resetb_sp_tsel" },
	{ 0x203, "key ctl   bits 2:0 resetb_sp_mode, 6:4 resetb_lp_tsel" },
	{ 0x204, "key ctl   bits 3:2 resetb_lp_mode, 5:4 pwrkey_sp_tsel" },
	{ 0x205, "key ctl   bits 2:0 pwrkey_sp_mode, 6:4 pwrkey_lp_tsel" },
	{ 0x206, "key ctl" },
	{ 0x208, "key ctl" },
	{ 0x20a, "key ctl" },
	{ 0x20c, "status   bit0 resetb long-press trigger" },
	{ 0x000, "low nibble resetb long-press level" },
};

#define REG_PWRKEY_STAT 0x0c0
#define REG_RESETB_TRIG 0x20c
#define BIT_PWRKEY 4
#define BIT_RESETB 0

static unsigned int poll_ms;
module_param(poll_ms, uint, 0444);
MODULE_PARM_DESC(poll_ms, "watch the two status registers for this long (max 600000)");

static unsigned int period_ms = 20;
module_param(period_ms, uint, 0444);
MODULE_PARM_DESC(period_ms, "poll period, default 20 ms");

static int read_one(struct spmi_device *sdev, u16 reg, u8 *val)
{
	int ret = spmi_ext_register_readl(sdev, reg, val, 1);

	if (ret)
		dev_info(&sdev->dev, "0x%04x read failed (%d)\n", reg, ret);
	return ret;
}

static void snapshot(struct spmi_device *sdev)
{
	unsigned int i;
	int failed = 0;

	for (i = 0; i < ARRAY_SIZE(key_regs); i++) {
		u8 val = 0;

		if (read_one(sdev, key_regs[i].reg, &val))
			failed++;
		else
			dev_info(&sdev->dev, "0x%04x = 0x%02x  %s\n",
				 key_regs[i].reg, val, key_regs[i].what);
	}
	dev_info(&sdev->dev, "snapshot done (%s)\n",
		 failed ? "some reads failed" : "all reads ok");
}

static int watch(struct spmi_device *sdev, unsigned int ms)
{
	ktime_t start = ktime_get();
	u8 pwr = 0, rst = 0;
	int ret, changes = 0;

	ret = read_one(sdev, REG_PWRKEY_STAT, &pwr);
	if (ret)
		return ret;
	ret = read_one(sdev, REG_RESETB_TRIG, &rst);
	if (ret)
		return ret;
	dev_info(&sdev->dev, "watching 0x%04x bit %u and 0x%04x bit %u for %u ms: start 0x%02x 0x%02x\n",
		 REG_PWRKEY_STAT, BIT_PWRKEY, REG_RESETB_TRIG, BIT_RESETB,
		 ms, pwr, rst);

	while (ktime_to_ms(ktime_sub(ktime_get(), start)) < ms) {
		u8 np, nr;

		msleep(period_ms);
		ret = read_one(sdev, REG_PWRKEY_STAT, &np);
		if (ret)
			return ret;
		ret = read_one(sdev, REG_RESETB_TRIG, &nr);
		if (ret)
			return ret;
		if (np != pwr || nr != rst) {
			dev_info(&sdev->dev, "+%lld ms: pwrkey=%u resetb=%u (0x%02x 0x%02x)\n",
				 ktime_to_ms(ktime_sub(ktime_get(), start)),
				 !!(np & BIT(BIT_PWRKEY)), !!(nr & BIT(BIT_RESETB)),
				 np, nr);
			pwr = np;
			rst = nr;
			changes++;
		}
	}
	dev_info(&sdev->dev, "watch done: %d change(s)\n", changes);
	return 0;
}

static int mt6361_keys_peek_probe(struct spmi_device *sdev)
{
	snapshot(sdev);
	if (poll_ms)
		watch(sdev, min(poll_ms, 600000u));
	return 0;
}

static const struct of_device_id mt6361_keys_peek_of_match[] = {
	{ .compatible = "mediatek,mt6361" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6361_keys_peek_of_match);

static struct spmi_driver mt6361_keys_peek_driver = {
	.probe = mt6361_keys_peek_probe,
	.driver = {
		.name = "mt6361-keys-peek",
		.of_match_table = mt6361_keys_peek_of_match,
	},
};
module_spmi_driver(mt6361_keys_peek_driver);

MODULE_DESCRIPTION("Read-only MT6361 PWRKEY/RESETB probe");
MODULE_LICENSE("GPL");
