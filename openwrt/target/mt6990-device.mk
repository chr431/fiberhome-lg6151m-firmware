
define Device/fiberhome_lg6151m
  DEVICE_VENDOR := FiberHome
  DEVICE_MODEL := LG6151M
  SOC := mt6990
  KERNEL_LOADADDR := 0x80080000
  KERNEL_ENTRY := 0x80080000
  DEVICE_DTS := mt6990-fiberhome-lg6151m
  DEVICE_DTS_DIR := ../dts
  DEVICE_PACKAGES := kmod-mt7996e kmod-mt7990-firmware \
	lg6151m-base-files lg6151m-slot lg6151m-hw lg6151m-modem luci-app-lg6151m
  IMAGES += boot_b.img rootfs_b.img
  IMAGE/boot_b.img := lg6851f-android-boot
  IMAGE/rootfs_b.img := append-rootfs | lg6851f-copy-rootfs-shortname
endef
TARGET_DEVICES += fiberhome_lg6151m
