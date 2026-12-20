#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# FiberHome LG6151M symmetric A/B OpenWrt sysupgrade platform hooks.

RAMFS_COPY_BIN='tar dd sha256sum wc grep sed cut mount umount cp mkdir sync hexdump rm awk tr mv rmdir head tail usign losetup date stat gzip mktemp'
RAMFS_COPY_DATA='/usr/sbin/lg6151m-slot /usr/sbin/lg6151m-upgrade /etc/lg6151m/keys/update.pub /etc/lg6151m-release'

platform_check_image() {
	[ "$#" -gt 1 ] && return 1
	/usr/sbin/lg6151m-upgrade verify "$1"
}

platform_copy_config() {
	local max_bytes=16777216 bsha buncomp pending pending_tmp
	[ -n "$UPGRADE_BACKUP" ] && [ -f "$UPGRADE_BACKUP" ] || return 0
	mkdir -p /data
	if ! grep -qs ' /data ' /proc/mounts 2>/dev/null; then
		mount -t ext4 /dev/mmcblk0p46 /data || return 1
	fi
	mkdir -p /data/v6/update
	gzip -t "$UPGRADE_BACKUP" 2>/dev/null || return 1
	buncomp=$(gzip -dc "$UPGRADE_BACKUP" 2>/dev/null | head -c $((max_bytes + 1)) | wc -c | tr -d ' ') || return 1
	[ "${buncomp:-0}" -le "$max_bytes" ] || return 1
	cp -f "$UPGRADE_BACKUP" /data/v6/update/sysupgrade.tgz || return 1
	bsha=$(sha256sum /data/v6/update/sysupgrade.tgz 2>/dev/null | awk '{print $1}') || return 1
	[ ${#bsha} -eq 64 ] || return 1
	pending=/data/v6/update/pending
	if [ -f "$pending" ]; then
		pending_tmp=$(mktemp "${pending}.tmp.XXXXXX") || return 1
		if ! (umask 077; awk -F= '$1 != "backup_sha256" && $1 != "backup_uncompressed_bytes" && $1 != "backup_members"' "$pending" > "$pending_tmp" \
			&& printf 'backup_sha256=%s\nbackup_uncompressed_bytes=%s\n' "$bsha" "$buncomp" >> "$pending_tmp" \
			&& mv "$pending_tmp" "$pending"); then
			rm -f "$pending_tmp"
			return 1
		fi
	fi
	sync
}

platform_do_upgrade() {
	mkdir -p /data
	if ! grep -qs ' /data ' /proc/mounts 2>/dev/null; then
		mount -t ext4 /dev/mmcblk0p46 /data || return 1
	fi
	/usr/sbin/lg6151m-upgrade apply "$1" --no-backup --no-reboot
}
