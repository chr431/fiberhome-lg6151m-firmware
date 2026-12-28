// SPDX-License-Identifier: GPL-2.0
/*
 * mt6361-pwrkey - the case's POWER key as a Linux power key.
 *
 * The key sits on the MT6361 PMIC's PWRKEY pin (measured 2026-11-27,
 * _local/evidence/2026-11-27-power-key/).  The register numbers were read
 * out of the vendor kernel's mt6361-keys driver, which carries no symbols:
 * PWRKEY's level is bit 4 of 0x0c0, 0 = pressed and 1 = released.
 *
 * Read only: every access is one SPMI byte read.  Nothing here writes a
 * register or requests an interrupt - the PMIC's own IRQ for the pin is
 * left alone, and so are the PMIC's mode and time registers (0x202-0x205).
 * The level is polled instead, so the driver asks nothing of the SPMI irq
 * domain and cannot lose an edge to a shared handler.
 *
 * What the PMIC does by itself is not this driver's to change: held for
 * 8.2-8.5 s, it cuts power whatever the kernel is doing (measured on this
 * box).  A user-space reader of this key therefore has less than that to
 * decide and to act.
 *
 * Binds the DT keys child (compatible mediatek,mt6361-keys) populated by
 * mt6361-core, accessing the parent SPMI device.
 */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/input.h>
#include <linux/platform_device.h>
#include <linux/spmi.h>

#define MT6361_REG_PWRKEY_STAT 0x0c0
#define MT6361_BIT_PWRKEY 4

static unsigned int poll_ms = 20;
module_param(poll_ms, uint, 0444);
MODULE_PARM_DESC(poll_ms, "poll period in ms, default 20");

struct mt6361_pwrkey {
	struct spmi_device *sdev;
	struct device *dev;
	struct input_dev *idev;
	u8 last;
};

static void mt6361_pwrkey_poll(struct input_dev *idev)
{
	struct mt6361_pwrkey *pk = input_get_drvdata(idev);
	u8 val = 0;
	int ret;

	ret = spmi_ext_register_readl(pk->sdev, MT6361_REG_PWRKEY_STAT, &val, 1);
	if (ret) {
		/* say it once per outage, and make the next good read count */
		if (pk->last != 0xff)
			dev_err(pk->dev, "0x%04x read failed (%d)\n",
				MT6361_REG_PWRKEY_STAT, ret);
		pk->last = 0xff;
		return;
	}
	if (val != pk->last) {
		pk->last = val;
		input_report_key(idev, KEY_POWER, !(val & BIT(MT6361_BIT_PWRKEY)));
		input_sync(idev);
	}
}

static void mt6361_pwrkey_close(struct input_dev *idev)
{
	/* a reader went away: the next one must not inherit a stale key;
	 * input_close_device() already holds idev->mutex. */
	struct mt6361_pwrkey *pk = input_get_drvdata(idev);

	if (test_bit(KEY_POWER, idev->key)) {
		input_report_key(idev, KEY_POWER, false);
		input_sync(idev);
	}
	pk->last = 0xff;
}

static int mt6361_pwrkey_probe(struct platform_device *pdev)
{
	struct mt6361_pwrkey *pk;
	struct input_dev *idev;
	struct spmi_device *sdev;
	int ret;

	if (!pdev->dev.parent)
		return -ENODEV;

	sdev = to_spmi_device(pdev->dev.parent);

	pk = devm_kzalloc(&pdev->dev, sizeof(*pk), GFP_KERNEL);
	if (!pk)
		return -ENOMEM;
	pk->sdev = sdev;
	pk->dev = &pdev->dev;
	pk->last = 0xff;

	idev = devm_input_allocate_device(&pdev->dev);
	if (!idev)
		return -ENOMEM;

	idev->name = "mt6361-pwrkey";
	idev->id.bustype = BUS_HOST;
	idev->dev.parent = &pdev->dev;
	idev->close = mt6361_pwrkey_close;
	input_set_capability(idev, EV_KEY, KEY_POWER);
	input_set_drvdata(idev, pk);
	pk->idev = idev;

	input_setup_polling(idev, mt6361_pwrkey_poll);
	input_set_poll_interval(idev, poll_ms);

	ret = input_register_device(idev);
	if (ret) {
		dev_err(&pdev->dev, "failed to register input: %d\n", ret);
		return ret;
	}
	dev_info(&pdev->dev, "MT6361 PWRKEY on KEY_POWER (%s), polled every %u ms\n",
		 idev->name, poll_ms);
	return 0;
}

static const struct of_device_id mt6361_pwrkey_of_match[] = {
	{ .compatible = "mediatek,mt6361-keys" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6361_pwrkey_of_match);

static struct platform_driver mt6361_pwrkey_driver = {
	.probe = mt6361_pwrkey_probe,
	.driver = {
		.name = "mt6361-pwrkey",
		.of_match_table = mt6361_pwrkey_of_match,
	},
};
module_platform_driver(mt6361_pwrkey_driver);

MODULE_DESCRIPTION("MT6361 PWRKEY as a polled power key");
MODULE_LICENSE("GPL");
