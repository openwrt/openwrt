#
# Copyright (C) 2016 lede-project.org
#
. /lib/functions.sh

zyxel_get_rootfs() {
	local rootfsdev

	if read -r cmdline < /proc/cmdline; then
		case "$cmdline" in
			*root=*)
				rootfsdev="${cmdline##*root=}"
				rootfsdev="${rootfsdev%% *}"
			;;
		esac

		echo "${rootfsdev}"
	fi
}

zyxel_do_upgrade() {
	local tar_file="$1"
	local board=$(board_name)
	local board_dir=$(tar tf "$tar_file" | grep -m 1 '^sysupgrade-.*/$')
	board_dir=${board_dir%/}

	case "$board" in
	zyxel,nbg6617)
		tar Oxf $tar_file ${board_dir}/kernel | mtd write - kernel

		if [ -n "$UPGRADE_BACKUP" ]; then
			tar Oxf $tar_file ${board_dir}/root | mtd -j "$UPGRADE_BACKUP" write - rootfs
		else
			tar Oxf $tar_file ${board_dir}/root | mtd write - rootfs
		fi
		;;
	zyxel,wsq50)
		# Identify our rootfs and kernel partitions
		local rootfs="$(zyxel_get_rootfs)"
		local kernel=

		[ -z "$board_dir" ] && echo "Upgrade failed: board directory not found!" && return 1
		[ -z "$rootfs" ] && echo "Upgrade failed: rootfs partition not found!" && return 1

		case "$rootfs" in
			"/dev/mmcblk0p5") # "rootfs"
				kernel=$(find_mmc_part "kernel")
			;;
			"/dev/mmcblk0p8") # "rootfs_1"
				kernel=$(find_mmc_part "kernel_1")
			;;
			*)
				echo "Upgrade failed: rootfs partition did not match expected value!"
				return 1
			;;
		esac

		if [ ! -b "$kernel" ] || [ ! -b "$rootfs" ]; then
			echo "Upgrade failed: target block device not found!"
			return 1
		fi

		# Validate archive members and image sizes before modifying active slot
		local kernel_size=$(tar tvf "$tar_file" "${board_dir}/kernel" 2>/dev/null | awk '{print $3}')
		local rootfs_size=$(tar tvf "$tar_file" "${board_dir}/root" 2>/dev/null | awk '{print $3}')
		local kernel_max=$(($(cat "/sys/class/block/$(basename "$kernel")/size" 2>/dev/null || echo 0) * 512))
		local rootfs_max=$(($(cat "/sys/class/block/$(basename "$rootfs")/size" 2>/dev/null || echo 0) * 512))

		if [ -z "$kernel_size" ] || [ -z "$rootfs_size" ] || \
		   [ "$kernel_size" -eq 0 ] || [ "$rootfs_size" -eq 0 ] || \
		   [ "$kernel_size" -gt "$kernel_max" ] || [ "$rootfs_size" -gt "$rootfs_max" ]; then
			echo "Upgrade failed: invalid kernel or rootfs image size!"
			return 1
		fi

		# Flash both rootfs and kernel
		echo "Flashing rootfs to ${rootfs}"
		if ! tar Oxf "$tar_file" "${board_dir}/root" > "$rootfs"; then
			echo "Failed to write rootfs - halting reboot to prevent brick" >&2
			sleep infinity
		fi

		echo "Flashing kernel to $kernel"
		if ! tar Oxf "$tar_file" "${board_dir}/kernel" > "$kernel"; then
			echo "Failed to write kernel - halting reboot to prevent brick" >&2
			sleep infinity
		fi


		EMMC_DATA_DEV="$(find_mmc_part rootfs_data)"
		if [ -b "$EMMC_DATA_DEV" ]; then
			export EMMC_DATA_DEV
			if [ -n "$UPGRADE_BACKUP" ]; then
				emmc_copy_config || echo "Warning: Failed to copy configuration backup!" >&2
			else
				dd if=/dev/zero of="$EMMC_DATA_DEV" bs=512 count=8 conv=fsync 2>/dev/null || \
					echo "Warning: Failed to wipe rootfs_data header!" >&2
			fi
		else
			echo "Warning: rootfs_data partition not found!" >&2
		fi

		sync
		umount -a
		reboot -f
		;;
	*)
		echo "Unknown board ${board} - aborting"
		return 1
		;;
	esac
}
