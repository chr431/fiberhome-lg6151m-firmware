// SPDX-License-Identifier: GPL-2.0
/*
 * mt6361-peek - read the MT6361 rails the modem cares about.
 *
 * Read only: every access is one SPMI "extended register read long" of a single
 * byte.  Built out of tree so it can be loaded and unloaded without touching
 * the boot image.  Reload it to take a fresh snapshot:
 *   rmmod mt6361_peek && insmod mt6361-peek.ko
 *
 * The register numbers are not arithmetic: the part skips two slots after
 * LDO7 and after LDO19, so the table below is the recovered one, not a stride
 * formula.  Names are the device tree's regulator-name values where they
 * exist; see docs/reference/mt6361-regulator.md.
 */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/spmi.h>

struct peek_reg {
	u16 reg;
	const char *what;
	const char *name;
};

/* buck enable registers */
static const struct peek_reg buck_regs[] = {
	{ 0x0311, "buck", "BUCK1" },
	{ 0x0351, "buck", "BUCK2" },
	{ 0x0391, "buck", "BUCK3" },
	{ 0x03d1, "buck", "BUCK4" },
	{ 0x0411, "buck", "BUCK5" },
	{ 0x0441, "buck", "BUCK6-cpu" },
	{ 0x0471, "buck", "BUCK7" },
	{ 0x04a1, "buck", "BUCK8-vrfdig" },
};

/* ldo enable registers, in device tree order (the part has no LDO20) */
static const struct peek_reg ldo_regs[] = {
	{ 0x0504, "ldo", "LDO1-vcn15" },
	{ 0x0524, "ldo", "LDO2-vrfio18" },
	{ 0x0544, "ldo", "LDO3-vio18" },
	{ 0x0564, "ldo", "LDO4-vrf18" },
	{ 0x0584, "ldo", "LDO5-vrf18aif" },
	{ 0x05a4, "ldo", "LDO6-va15" },
	{ 0x05c4, "ldo", "LDO7-vio075" },
	{ 0x0604, "ldo", "LDO8-va12_1" },
	{ 0x0624, "ldo", "LDO9-va12_2" },
	{ 0x0644, "ldo", "LDO10-vsram_proc" },
	{ 0x0664, "ldo", "LDO11-vrf13" },
	{ 0x0684, "ldo", "LDO12-vrf13aif" },
	{ 0x06a4, "ldo", "LDO13-vrf12" },
	{ 0x06c4, "ldo", "LDO14-vmdd2h" },
	{ 0x06e4, "ldo", "LDO15-vmdd2l" },
	{ 0x0704, "ldo", "LDO16-vrf09" },
	{ 0x0724, "ldo", "LDO17-vrf09aif" },
	{ 0x0744, "ldo", "LDO18-vsram_digrf" },
	{ 0x0764, "ldo", "LDO19-vsram_modem" },
	{ 0x07a4, "ldo", "LDO21-vsram_core" },
	{ 0x07c4, "ldo", "LDO22-vmddr" },
	{ 0x07e4, "ldo", "LDO23-vmddq" },
	{ 0x0804, "ldo", "LDO24" },
	{ 0x0824, "ldo", "LDO25" },
	{ 0x0844, "ldo", "LDO26" },
	{ 0x0864, "ldo", "LDO27" },
	{ 0x0884, "ldo", "LDO28" },
	{ 0x08a4, "ldo", "LDO29" },
	{ 0x08c4, "ldo", "LDO30" },
};

/* selectors and the vsel-on bits that make a selector take effect */
static const struct peek_reg vsel_regs[] = {
	{ 0x0226, "vson", "bucks" },
	{ 0x0229, "vson", "sram-ldos" },
	{ 0x0232, "vsel", "BUCK6-cpu" },
	{ 0x0230, "vsel", "BUCK8-vrfdig" },
	{ 0x023a, "vsel", "LDO19-vsram_modem" },
	{ 0x0238, "vsel", "LDO10-vsram_proc" },
};

static unsigned int peek_reg;
module_param(peek_reg, uint, 0444);
MODULE_PARM_DESC(peek_reg, "extra 16-bit register to read");

static int read_one(struct spmi_device *sdev, const struct peek_reg *r)
{
	u8 val = 0;
	int ret;

	ret = spmi_ext_register_readl(sdev, r->reg, &val, 1);
	if (ret)
		dev_info(&sdev->dev, "0x%04x %-4s %-20s read failed (%d)\n",
			 r->reg, r->what, r->name, ret);
	else
		dev_info(&sdev->dev, "0x%04x %-4s %-20s = 0x%02x\n",
			 r->reg, r->what, r->name, val);
	return ret;
}

static int read_table(struct spmi_device *sdev, const struct peek_reg *t,
		      size_t n)
{
	size_t i;
	int ret = 0;

	for (i = 0; i < n; i++)
		ret |= read_one(sdev, &t[i]);

	return ret;
}

static int mt6361_peek_probe(struct spmi_device *sdev)
{
	int ret = 0;

	dev_info(&sdev->dev, "MT6361 USID %u: rail snapshot\n", sdev->usid);

	ret |= read_table(sdev, buck_regs, ARRAY_SIZE(buck_regs));
	ret |= read_table(sdev, ldo_regs, ARRAY_SIZE(ldo_regs));
	ret |= read_table(sdev, vsel_regs, ARRAY_SIZE(vsel_regs));

	if (peek_reg) {
		u8 val = 0;
		int r = spmi_ext_register_readl(sdev, (u16)peek_reg, &val, 1);

		dev_info(&sdev->dev, "0x%04x extra = ret %d value 0x%02x\n",
			 peek_reg, r, val);
	}

	dev_info(&sdev->dev, "MT6361 snapshot done (%s)\n",
		 ret ? "some reads failed" : "all reads ok");
	return 0;
}

static const struct of_device_id mt6361_peek_of_match[] = {
	{ .compatible = "mediatek,mt6361" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6361_peek_of_match);

static struct spmi_driver mt6361_peek_driver = {
	.probe = mt6361_peek_probe,
	.driver = {
		.name = "mt6361-peek",
		.of_match_table = mt6361_peek_of_match,
	},
};
module_spmi_driver(mt6361_peek_driver);

MODULE_DESCRIPTION("Read-only MT6361 rail probe");
MODULE_LICENSE("GPL");
