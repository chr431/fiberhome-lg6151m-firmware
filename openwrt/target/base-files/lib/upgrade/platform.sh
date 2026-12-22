#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# FiberHome LG6151M symmetric A/B OpenWrt sysupgrade platform hooks.

RAMFS_COPY_BIN='tar dd sha256sum wc grep sed cut mount umount cp mkdir sync hexdump rm awk tr mv rmdir head tail usign losetup date stat gzip mktemp find chmod dirname basename sort uniq ls cat logger'
RAMFS_COPY_DATA='/lib/lg6151m/common.sh /usr/sbin/lg6151m-slot /usr/sbin/lg6151m-upgrade /usr/sbin/lg6151m-backup-stage /usr/sbin/lg6151m-pkg-snapshot /etc/lg6151m/keys/update.pub /etc/lg6151m-release /etc/apk/world /rom/etc/apk/world /lib/apk/db/installed /rom/lib/apk/db/installed /etc/lg6151m/https.conf /etc/rc.d /rom/etc/rc.d'

platform_check_image() {
	[ "$#" -gt 1 ] && return 1
	/usr/sbin/lg6151m-upgrade verify "$1"
}

platform_copy_config() {
	local data_mnt="${LG_DATA_MNT:-/data}"
	local upd_dir="${LG_UPDATE_DIR:-$data_mnt/v6/update}"
	local backup_stage="${LG_BACKUP_STAGE:-/usr/sbin/lg6151m-backup-stage}"
	local pkg_snapshot="${LG_PKG_SNAPSHOT:-/usr/sbin/lg6151m-pkg-snapshot}"
	[ -n "${UPGRADE_BACKUP:-}" ] && [ -f "$UPGRADE_BACKUP" ] || return 0
	if [ -z "${LG_UPDATE_DIR:-}" ]; then
		mkdir -p "$data_mnt"
		if ! grep -qs " $data_mnt " /proc/mounts 2>/dev/null; then
			mount -t ext4 "${LG_DATA_DEV:-/dev/mmcblk0p46}" "$data_mnt" || return 1
		fi
	fi
	mkdir -p "$upd_dir" || return 1
	[ -x "$backup_stage" ] || return 1
	"$backup_stage" \
		--src "$UPGRADE_BACKUP" \
		--out "$upd_dir/sysupgrade.tgz" \
		--pending "$upd_dir/pending" >/dev/null || return 1
	if [ -x "$pkg_snapshot" ]; then
		"$pkg_snapshot" \
			--out "$upd_dir/pkg-manifest" \
			--pending "$upd_dir/pending" >/dev/null || true
	fi
	sync
}

platform_do_upgrade() {
	mkdir -p /data
	if ! grep -qs ' /data ' /proc/mounts 2>/dev/null; then
		mount -t ext4 /dev/mmcblk0p46 /data || return 1
	fi
	/usr/sbin/lg6151m-upgrade apply "$1" --no-backup --no-packages --no-reboot
}
