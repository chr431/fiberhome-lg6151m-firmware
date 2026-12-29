# SPDX-License-Identifier: GPL-2.0-only
#
# MediaTek MT6990 / T830 devices

define Device/fiberhome_lg6151m
  DEVICE_VENDOR := FiberHome
  DEVICE_MODEL := LG6151M
  SOC := mt6990
  KERNEL_LOADADDR := 0x80080000
  KERNEL_ENTRY := 0x80080000
  DEVICE_DTS := mt6990-fiberhome-lg6151m
  DEVICE_DTS_DIR := ../dts
  DEVICE_PACKAGES := kmod-mt7996e -kmod-gpio-button-hotplug \
	lg6151m-base-files lg6151m-slot lg6151m-hw lg6151m-modem luci-app-lg6151m
  IMAGES += rootfs_b.img
  IMAGE/rootfs_b.img := append-rootfs
endef
TARGET_DEVICES += fiberhome_lg6151m
