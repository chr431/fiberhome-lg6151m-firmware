// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal MFD core driver for the MediaTek MT6361 SPMI PMIC.
 *
 * Binds the SPMI device node (compatible "mediatek,mt6361") and populates
 * its device-tree children as platform devices whose parent is the SPMI
 * device, allowing dedicated child drivers (mt6361-pwrkey, mt6361-regulator)
 * to share access to the same SPMI USID without colliding on the bus node.
 *
 * Intentionally performs no SPMI register writes and does not configure the
 * PMIC IRQ controller; preloader/modem-owned rails and timing registers remain
 * untouched (ADR-0044).
 */
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/spmi.h>

static int mt6361_core_probe(struct spmi_device *sdev)
{
	return devm_of_platform_populate(&sdev->dev);
}

static const struct of_device_id mt6361_core_of_match[] = {
	{ .compatible = "mediatek,mt6361" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6361_core_of_match);

static struct spmi_driver mt6361_core_driver = {
	.probe = mt6361_core_probe,
	.driver = {
		.name = "mt6361-core",
		.of_match_table = mt6361_core_of_match,
	},
};
module_spmi_driver(mt6361_core_driver);

MODULE_DESCRIPTION("MediaTek MT6361 minimal SPMI MFD core");
MODULE_LICENSE("GPL");
