RAMFS_COPY_BIN='fitblk fit_check_sign'

REQUIRE_IMAGE_METADATA=1

nokia_initial_setup()
{
	[ "$(rootfs_type)" = "tmpfs" ] || return 0

	fw_setenv bootcmd "flash read 0xc0000 0x800000 0x85000000; bootm 0x85000000"
}

tclinux_do_upgrade() {
	local cmd="cat"
	local data_mtd

	[ -e /dev/fit0 ] && fitblk /dev/fit0

	if fwtool -q -i /dev/null "$1"; then
		cmd="fwtool -i /dev/null -T -"
	fi

	# rootfs_data sits on its own MTD and is not reformatted by
	# nand_upgrade_ubinized; wipe it so stale overlay files cannot
	# survive a sysupgrade, then recreate the volume so config restore
	# has a target and the preinit hook does not need to do it on boot.
	data_mtd="$(find_mtd_index rootfs_data)"
	if [ -n "$data_mtd" ]; then
		nand_detach_ubi rootfs_data || nand_do_upgrade_failed
		ubiformat "/dev/mtd$data_mtd" -y || nand_do_upgrade_failed
		ubiattach -m "$data_mtd" || nand_do_upgrade_failed
		ubimkvol "/dev/$(nand_find_ubi rootfs_data)" -m -N rootfs_data || nand_do_upgrade_failed
	fi

	CI_UBIPART="tclinux_slave"
	nand_do_flash_file "$1" "$cmd" || nand_do_upgrade_failed
	CI_UBIPART="tclinux"
	nand_do_flash_file "$1" "$cmd" || nand_do_upgrade_failed
	CI_DATA_UBIPART="rootfs_data"
	nand_do_upgrade_success
}

platform_check_image() {
	local board=$(board_name)

	case "$board" in
	nokia,xg-040g-mf-ubi)
		fit_check_image "$1"
		return $?
		;;
	vsol,v2901q-a | vsol,v2902a-s)
		nand_do_platform_check "$board" "$1" || return $?
		notify_firmware_no_backup
		;;
	*)
		nand_do_platform_check "$board" "$1"
		return $?
		;;
	esac

	return 0
}

platform_do_upgrade() {
	local board=$(board_name)

	case "$board" in
	nokia,xg-040g-mf-ubi)
		fit_do_upgrade "$1"
		;;
	vsol,v2901q-a | vsol,v2902a-s)
		tclinux_do_upgrade "$1"
		;;
	*)
		nand_do_upgrade "$1"
		;;
	esac
}

platform_pre_upgrade() {
	local board=$(board_name)

	case "$board" in
	nokia,xg-040g-mf)
		nokia_initial_setup
		;;
	*)
		;;
	esac
}
