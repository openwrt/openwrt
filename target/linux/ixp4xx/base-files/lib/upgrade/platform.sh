# SPDX-License-Identifier: GPL-2.0-or-later

REQUIRE_IMAGE_METADATA=1

platform_check_image() {
	local board=$(board_name)

	case "$board" in
	netgear,wg302v1)
		return 0
		;;
	snapgear,sg580)
		[ "$(get_magic_long "$1")" = "453dcd28" ] && return 0
		echo "Invalid image: the SG580 boot loader header is missing."
		return 1
		;;
	esac

	echo "Sysupgrade is not yet supported on $board."
	return 1
}

platform_do_upgrade() {
	local board=$(board_name)

	case "$board" in
	netgear,wg302v1)
		PART_NAME=rootfs
		default_do_upgrade "$1"
		;;
	snapgear,sg580)
		# Boot loader header, loader, kernel and root file system
		PART_NAME=image
		default_do_upgrade "$1"
		;;
	esac
}
