#
# Copyright (C) 2011 OpenWrt.org
#

PART_NAME=firmware
REQUIRE_IMAGE_METADATA=1

platform_check_image() {
	local board=$(board_name)

	case "$board" in
	cisco,air-cap2702i|\
	cisco,air-cap3602i|\
	cisco,air-cap3702i)
		echo "Sysupgrade is not currently supported on $board (copy initramfs-kernel.bin to flash: via ROMMON)."
		return 1
		;;
	cznic,turris1x)
		turris1x_check_image "$1"
		return $?
		;;
	esac

	return 0
}

platform_do_upgrade() {
	local board=$(board_name)

	case "$board" in
	cisco,air-cap2702i|\
	cisco,air-cap3602i|\
	cisco,air-cap3702i)
		echo "Sysupgrade is not currently supported on $board (copy initramfs-kernel.bin to flash: via ROMMON)."
		return 1
		;;
	cznic,turris1x)
		turris1x_do_upgrade "$1"
		;;
	hpe,msm460|\
	ocedo,panda|\
	sophos,red-15w-rev1|\
	watchguard,firebox-t10|\
	watchguard,firebox-t15|\
	watchguard,xtm330)
		nand_do_upgrade "$1"
		;;
	watchguard,firebox-t30)
		watchguard_sdcard_do_upgrade "$1"
		;;
	*)
		default_do_upgrade "$1"
		;;
	esac
}
