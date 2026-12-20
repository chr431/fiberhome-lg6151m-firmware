ARCH:=aarch64
SUBTARGET:=mt6990
BOARDNAME:=MT6990 / T830
CPU_TYPE:=cortex-a55
CPU_SUBTYPE:=neon-vfpv4
KERNELNAME:=Image dtbs

FEATURES+=boot-part ext4 fpu gpio pci pcie rootfs-part rtc squashfs usb usbgadget

DEFAULT_PACKAGES += fitblk kmod-usb3
