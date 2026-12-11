#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# FiberHome LG6151M symmetric A/B OpenWrt sysupgrade platform hooks.

RAMFS_COPY_BIN='tar dd sha256sum wc grep sed cut mount umount cp mkdir sync hexdump rm awk tr mv rmdir head tail usign losetup date stat'
RAMFS_COPY_DATA='/usr/sbin/lg6151m-slot /usr/sbin/lg6151m-upgrade /etc/lg6151m/keys/update.pub /etc/lg6151m-release'

platform_check_image() {
	[ "$#" -gt 1 ] && return 1
	/usr/sbin/lg6151m-upgrade verify "$1"
}

platform_copy_config() {
	[ -n "$UPGRADE_BACKUP" ] && [ -f "$UPGRADE_BACKUP" ] || return 0
	mkdir -p /data
	if ! grep -qs ' /data ' /proc/mounts 2>/dev/null; then
		mount -t ext4 /dev/mmcblk0p46 /data || return 1
	fi
	mkdir -p /data/v6/update
	cp -f "$UPGRADE_BACKUP" /data/v6/update/sysupgrade.tgz || return 1
	sync
}

platform_do_upgrade() {
	mkdir -p /data
	if ! grep -qs ' /data ' /proc/mounts 2>/dev/null; then
		mount -t ext4 /dev/mmcblk0p46 /data || return 1
	fi
	/usr/sbin/lg6151m-upgrade apply "$1" --no-backup --no-reboot
}
