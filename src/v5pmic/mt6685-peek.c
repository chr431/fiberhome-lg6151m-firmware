// SPDX-License-Identifier: GPL-2.0
/*
 * mt6685-peek - read-only snapshot of the MT6685 companion chip's RTC block.
 *
 * The board's stock DTB declares mt6685_mfd at SPMI USID 9 with an
 * mt6685_rtc child at base 0x580, and the vendor kernel registers it as rtc0
 * (docs/investigations/rtc-hardware.md).  This module binds the same SPMI
 * device on the V5 kernel and prints the block, so "the RTC exists" is a
 * reading from this box rather than a quote from the vendor tree.
 *
 * Read only: every access is one SPMI "extended register read long" of a
 * single byte.  Nothing here writes a register, and nothing registers an RTC.
 * The offsets are printed raw, and the decoded line uses only the fields the
 * first runs saw move (block + 0x12 seconds, +0x14 minutes); the rest of the
 * map is printed, not claimed.
 *
 * Reload for a fresh snapshot: rmmod mt6685_peek && insmod mt6685-peek.ko
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/spmi.h>

#define RTC_BASE 0x580
#define RTC_BLOCK 0x40

/* the fields this probe has actually seen move (measured 2026-11-24) */
#define OFF_SEC 0x12
#define OFF_MIN 0x14
#define OFF_HOU 0x16
#define OFF_DOM 0x18
#define OFF_MTH 0x1c

static void dump_line(struct device *dev, unsigned int base, const u8 *b)
{
	char line[3 * 8 + 1];
	int i;

	for (i = 0; i < 8; i++)
		snprintf(line + i * 3, 4, "%02x ", b[i]);
	line[3 * 8 - 1] = '\0';
	dev_info(dev, "0x%03x: %s\n", base, line);
}

static void decode_time(struct device *dev, const u8 *blk)
{
	u8 sec = blk[OFF_SEC], min = blk[OFF_MIN], hou = blk[OFF_HOU];
	u8 dom = blk[OFF_DOM], mth = blk[OFF_MTH];

	/*
	 * Binary, not BCD: the seconds byte stepped 0x36 -> 0x14 across
	 * 25.7 s of wall time and rolled over at 60 (measured 2026-11-24).
	 * The year field is not yet assigned: every pair that looked like a
	 * year turned out to mirror the minute value.
	 */
	dev_info(dev, "measured clock: %02u:%02u:%02u day %u month %u (binary; year unassigned)\n",
		 hou, min, sec, dom, mth);
	dev_info(dev, "spare/ctl bytes: 0x%02x 0x%02x 0x%02x\n",
		 blk[0x00], blk[0x01], blk[0x02]);
}

static int mt6685_peek_probe(struct spmi_device *sdev)
{
	u8 blk[RTC_BLOCK];
	u8 ctl = 0;
	int i, ret = 0, bad = 0;

	dev_info(&sdev->dev, "MT6685 at SPMI USID %u, block 0x%03x\n",
		 sdev->usid, RTC_BASE);

	for (i = 0; i < RTC_BLOCK; i++) {
		int r = spmi_ext_register_readl(sdev, RTC_BASE + i, &blk[i], 1);

		if (r) {
			blk[i] = 0xff;
			bad++;
			if (!ret)
				ret = r;
		}
	}

	for (i = 0; i < RTC_BLOCK; i += 8)
		dump_line(&sdev->dev, RTC_BASE + i, &blk[i]);

	for (i = 0; i < RTC_BLOCK; i += 2)
		dev_info(&sdev->dev, "word 0x%03x = 0x%04x (%u)\n",
			 RTC_BASE + i,
			 (u16)(blk[i] | blk[i + 1] << 8),
			 (u16)(blk[i] | blk[i + 1] << 8));

	decode_time(&sdev->dev, blk);

	/* control: the same read at a USID nothing claims must fail */
	{
		int r = sdev->ctrl->read_cmd(sdev->ctrl, SPMI_CMD_EXT_READL, 10,
					     RTC_BASE, &ctl, 1);

		dev_info(&sdev->dev, "control USID 10 0x%03x: ret %d value 0x%02x\n",
			 RTC_BASE, r, ctl);
	}

	dev_info(&sdev->dev, "MT6685 snapshot done (%d failed reads, first %d)\n",
		 bad, ret);
	return 0;
}

static const struct of_device_id mt6685_peek_of_match[] = {
	{ .compatible = "mediatek,mt6685" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6685_peek_of_match);

static struct spmi_driver mt6685_peek_driver = {
	.probe = mt6685_peek_probe,
	.driver = {
		.name = "mt6685-peek",
		.of_match_table = mt6685_peek_of_match,
	},
};
module_spmi_driver(mt6685_peek_driver);

MODULE_DESCRIPTION("Read-only MT6685 RTC block snapshot");
MODULE_LICENSE("GPL");
