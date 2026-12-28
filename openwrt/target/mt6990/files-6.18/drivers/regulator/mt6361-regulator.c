// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal regulator driver for the MediaTek MT6361 PMIC (LDO27 / vusb only).
 *
 * Exposes only LDO27 ("vusb"), which supplies usb@11201000's vusb33-supply
 * (phandle 0x5d in the LG6151M board DT). Modem-firmware-owned rails
 * (BUCK6 cpu, BUCK8 vrfdig, LDO19 vsram_modem) are intentionally omitted so
 * Linux never contends with modem firmware (see docs/reference/mt6361-regulator.md).
 *
 * Voltage selection is intentionally fixed read-only at 3.3 V to avoid
 * writing unverified selector encodings; only LDO27's verified enable bit
 * (register 0x0864 bit 0) is managed. If firmware already enabled LDO27,
 * .enable() returns without issuing a redundant SPMI write.
 */
#include <linux/bitops.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/spmi.h>

#define MT6361_REG_LDO27_EN	0x0864
#define MT6361_LDO27_EN_BIT	BIT(0)
#define MT6361_VUSB_UV		3300000

struct mt6361_ldo27 {
	struct spmi_device *sdev;
};

static int mt6361_ldo27_is_enabled(struct regulator_dev *rdev)
{
	struct mt6361_ldo27 *data = rdev_get_drvdata(rdev);
	u8 val = 0;
	int ret;

	ret = spmi_ext_register_readl(data->sdev, MT6361_REG_LDO27_EN, &val, 1);
	if (ret)
		return ret;

	return !!(val & MT6361_LDO27_EN_BIT);
}

static int mt6361_ldo27_enable(struct regulator_dev *rdev)
{
	struct mt6361_ldo27 *data = rdev_get_drvdata(rdev);
	u8 val = 0;
	int ret;

	ret = spmi_ext_register_readl(data->sdev, MT6361_REG_LDO27_EN, &val, 1);
	if (ret)
		return ret;

	if (val & MT6361_LDO27_EN_BIT)
		return 0;

	val |= MT6361_LDO27_EN_BIT;
	return spmi_ext_register_writel(data->sdev, MT6361_REG_LDO27_EN, &val, 1);
}

static int mt6361_ldo27_disable(struct regulator_dev *rdev)
{
	struct mt6361_ldo27 *data = rdev_get_drvdata(rdev);
	u8 val = 0;
	int ret;

	ret = spmi_ext_register_readl(data->sdev, MT6361_REG_LDO27_EN, &val, 1);
	if (ret)
		return ret;

	if (!(val & MT6361_LDO27_EN_BIT))
		return 0;

	val &= ~MT6361_LDO27_EN_BIT;
	return spmi_ext_register_writel(data->sdev, MT6361_REG_LDO27_EN, &val, 1);
}

static const struct regulator_ops mt6361_ldo27_ops = {
	.is_enabled = mt6361_ldo27_is_enabled,
	.enable = mt6361_ldo27_enable,
	.disable = mt6361_ldo27_disable,
	.list_voltage = regulator_list_voltage_linear,
};

static const struct regulator_desc mt6361_ldo27_desc = {
	.name = "vusb",
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &mt6361_ldo27_ops,
	.n_voltages = 1,
	.min_uV = MT6361_VUSB_UV,
	.uV_step = 0,
};

static int mt6361_regulator_probe(struct platform_device *pdev)
{
	struct regulator_config config = {};
	struct mt6361_ldo27 *data;
	struct regulator_dev *rdev;
	struct device_node *np;
	struct spmi_device *sdev;
	u8 val = 0;
	int ret;

	if (!pdev->dev.parent)
		return -ENODEV;

	sdev = to_spmi_device(pdev->dev.parent);

	np = of_get_child_by_name(pdev->dev.of_node, "LDO27");
	if (!np) {
		dev_err(&pdev->dev, "missing LDO27 child node\n");
		return -ENODEV;
	}

	ret = spmi_ext_register_readl(sdev, MT6361_REG_LDO27_EN, &val, 1);
	if (ret) {
		of_node_put(np);
		return dev_err_probe(&pdev->dev, ret,
				     "failed to read LDO27 enable reg 0x%04x\n",
				     MT6361_REG_LDO27_EN);
	}

	data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
	if (!data) {
		of_node_put(np);
		return -ENOMEM;
	}
	data->sdev = sdev;

	config.dev = &pdev->dev;
	config.of_node = np;
	config.driver_data = data;

	rdev = devm_regulator_register(&pdev->dev, &mt6361_ldo27_desc, &config);
	of_node_put(np);
	if (IS_ERR(rdev))
		return dev_err_probe(&pdev->dev, PTR_ERR(rdev),
				     "failed to register LDO27 (vusb)\n");

	dev_info(&pdev->dev, "registered LDO27 (vusb) at 0x%04x (val=0x%02x, %s)\n",
		 MT6361_REG_LDO27_EN, val,
		 (val & MT6361_LDO27_EN_BIT) ? "enabled" : "disabled");
	return 0;
}

static const struct of_device_id mt6361_regulator_of_match[] = {
	{ .compatible = "mediatek,mt6361-regulator" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6361_regulator_of_match);

static struct platform_driver mt6361_regulator_driver = {
	.probe = mt6361_regulator_probe,
	.driver = {
		.name = "mt6361-regulator",
		.of_match_table = mt6361_regulator_of_match,
	},
};
module_platform_driver(mt6361_regulator_driver);

MODULE_DESCRIPTION("MediaTek MT6361 LDO27 (vusb) regulator driver");
MODULE_LICENSE("GPL");
