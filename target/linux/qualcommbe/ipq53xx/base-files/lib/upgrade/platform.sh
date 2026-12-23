REQUIRE_IMAGE_METADATA=1
RAMFS_COPY_BIN='dumpimage fitblk fit_check_sign'

ipq53xx_remove_ubi_volume() {
	local ubidev="$1"
	local volname="$2"
	local ubivol

	ubivol=$(nand_find_volume "$ubidev" "$volname")
	[ -z "$ubivol" ] || {
		echo "Removing legacy $volname volume"
		ubirmvol "/dev/$ubidev" --name="$volname" || return 1
	}
}

ipq53xx_prepare_upgrade() {
	local mtdnum
	local ubidev

	mtdnum=$(find_mtd_index "$CI_UBIPART")
	if [ -z "$mtdnum" ]; then
		echo "Unable to find UBI MTD partition $CI_UBIPART"
		return 1
	fi

	ubidev=$(nand_find_ubi "$CI_UBIPART")
	if [ -z "$ubidev" ]; then
		ubiattach --mtdn="$mtdnum" || return 1
		ubidev=$(nand_find_ubi "$CI_UBIPART")
	fi

	[ -n "$ubidev" ] || return 1

	# Stock firmware keeps its rootfs and Wi-Fi firmware in separate UBI
	# volumes; OpenWrt uses rootfs_data and ships firmware in the rootfs.
	ipq53xx_remove_ubi_volume "$ubidev" ubi_rootfs || return 1
	ipq53xx_remove_ubi_volume "$ubidev" wifi_fw || return 1
}

platform_do_upgrade() {
	case "$(board_name)" in
	iodata,wn-7d36qr)
		CI_UBIPART="rootfs"
		ipq53xx_prepare_upgrade || return 1
		nand_do_upgrade "$1"
		;;
	*)
		echo "Sysupgrade is not supported on your board yet."
		return 1
		;;
	esac
}

platform_check_image() {
	[ "$#" -gt 1 ] && return 1

	case "$(board_name)" in
	iodata,wn-7d36qr)
		if [ "$(get_magic_long "$1")" = "d00dfeed" ]; then
			echo "This is a FIT/factory image, not a sysupgrade tar."
			return 1
		fi
		nand_do_platform_check "iodata_wn-7d36qr" "$1"
		;;
	*)
		echo "Sysupgrade is not supported on your board yet."
		return 1
		;;
	esac
}
