platform_check_image() {
	legacy_sdcard_check_image "$1"
}

platform_copy_config() {
	local partdev

	if [ -n "$EMMC_ROOTFS_BLOCKS" ] &&
	   [ "$(wc -c < "$UPGRADE_BACKUP")" -le $((EMMC_OVERLAY_BLOCKS * 512)) ] &&
	   emmc_copy_config; then
		return
	fi

	if export_partdevice partdev 1; then
		mount -t vfat -o rw,noatime "/dev/$partdev" /mnt
		cp -af "$UPGRADE_BACKUP" "/mnt/$BACKUP_FILE"
		umount /mnt
	fi
}

platform_do_upgrade() {
	legacy_sdcard_do_upgrade "$1"
}
