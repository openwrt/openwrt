REQUIRE_IMAGE_METADATA=1
RAMFS_COPY_BIN='df dumpimage fitblk fit_check_sign mktemp sha256sum fw_printenv fw_setenv'
RAMFS_COPY_DATA='/etc/fw_env.config /var/lock/fw_printenv.lock'

remove_oem_ubi_rootfs() {
	local mtdnum
	local ubidev
	local ubivol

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

	ubivol=$(nand_find_volume "$ubidev" ubi_rootfs)
	[ -z "$ubivol" ] || {
		echo "Removing legacy ubi_rootfs volume"
		ubirmvol "/dev/$ubidev" --name=ubi_rootfs || return 1
	}
}

platform_do_upgrade() {
	case "$(board_name)" in
	tplink,archer-be550-v2)
		if grep -q 'ubi.mtd=rootfs_1' /proc/cmdline; then
			CI_UBIPART="rootfs"
			boot_idx=0
		else
			CI_UBIPART="rootfs_1"
			boot_idx=1
		fi
		remove_oem_ubi_rootfs || return 1
		sync
		nand_do_flash_file "$1" || nand_do_upgrade_failed
		# Set the flag last, U-Boot keeps a failed slot's ubi.mtd= on fallback.
		fw_setenv tp_boot_idx "$boot_idx" || {
			echo "failed to set tp_boot_idx $boot_idx"
			nand_do_upgrade_failed
		}
		nand_do_upgrade_success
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
	tplink,archer-be550-v2)
		nand_do_platform_check "$(board_name)" "$1"
		;;
	*)
		echo "Sysupgrade is not supported on your board yet."
		return 1
		;;
	esac
}
