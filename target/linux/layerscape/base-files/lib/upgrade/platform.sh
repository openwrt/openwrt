#
# Copyright 2015-2019 Traverse Technologies
# Copyright 2020 NXP
#

REQUIRE_IMAGE_METADATA=1

platform_do_upgrade_sdboot() {
	local diskdev partdev parttype=ext4
	local tar_file="$1"
	local board_dir=$(tar tf $tar_file | grep -m 1 '^sysupgrade-.*/$')
	board_dir=${board_dir%/}

	export_bootdevice && export_partdevice diskdev 0 || {
		echo "Unable to determine upgrade device"
		return 1
	}

	if export_partdevice partdev 1; then
		mount -t $parttype -o rw,noatime "/dev/$partdev" /mnt 2>&1
		echo "Writing kernel..."
		tar xf $tar_file ${board_dir}/kernel -O > /mnt/fitImage
		umount /mnt
	fi

	echo "Erasing rootfs..."
	dd if=/dev/zero of=/dev/mmcblk0p2 bs=1M > /dev/null 2>&1
	echo "Writing rootfs..."
	tar xf $tar_file ${board_dir}/root -O  | dd of=/dev/mmcblk0p2 bs=512k > /dev/null 2>&1

}

platform_do_upgrade_traverse_slotubi() {
	part="$(awk -F 'ubi.mtd=' '{printf $2}' /proc/cmdline | sed -e 's/ .*$//')"
	echo "Active boot slot: ${part}"
	new_active_sys="b"

	if [ ! -z "${part}" ]; then
		if [ "${part}" = "ubia" ]; then
			CI_UBIPART="ubib"
		else
			CI_UBIPART="ubia"
			new_active_sys="a"
		fi
	fi
	echo "Updating UBI part ${CI_UBIPART}"
	fw_setenv "openwrt_active_sys" "${new_active_sys}"
	nand_do_upgrade "$1"
	return $?
}

t40_get_image_sizes() {
	local tar_file="$1" tar_opt="$2" board_dir="$3"
	local list root_size

	list=$(tar t${tar_opt}vf - < "$tar_file") || return 1
	T40_FIT_SIZE=$(echo "$list" | awk -v f="$board_dir/kernel" '$NF == f { print $3 }')
	root_size=$(echo "$list" | awk -v f="$board_dir/root" '$NF == f { print $3 }')
	[ "${T40_FIT_SIZE:-0}" -gt 0 ] && [ "${root_size:-0}" -gt 0 ] || {
		echo "Missing or empty T40 FIT or SquashFS"
		return 1
	}

	# rootdisk starts the overlay at the next 64 KiB boundary.
	T40_ROOTFS_BLOCKS=$(((root_size + 65535) / 65536 * 128))
}

t40_check_space() {
	local sectors backup_size="${1:-4096}"

	export_bootdevice && [ -n "$BOOTDEV_DISKSEQ" ] &&
		export_partdevice rootpart 4 && export_partdevice bootpart 3 &&
		[ "$(cmdline_get_var root)" = "/dev/$rootpart" ] || {
		echo "Unable to determine T40 upgrade device"
		return 1
	}

	read -r sectors < "/sys/class/block/$bootpart/size" || return 1
	[ "$T40_FIT_SIZE" -le $((sectors * 512)) ] || {
		echo "T40 boot partition too small"
		return 1
	}

	read -r sectors < "/sys/class/block/$rootpart/size" || return 1
	[ "$sectors" -ge $((T40_ROOTFS_BLOCKS + (backup_size + 511) / 512)) ] || {
		echo "T40 root partition too small"
		return 1
	}
}

platform_do_upgrade_t40() {
	local rootpart bootpart
	local tar_file="$1"
	local tar_opt="$(identify_if_gzip "$1")"
	local board_dir="sysupgrade-${board//,/_}"
	local tmpdir
	local fit_img backup_size

	# The backup is created after image validation.
	if [ -n "$UPGRADE_BACKUP" ]; then
		backup_size=$(wc -c < "$UPGRADE_BACKUP") || return 1
	fi
	t40_get_image_sizes "$tar_file" "$tar_opt" "$board_dir" || return 1
	t40_check_space "$backup_size" || return 1

	tmpdir=$(busybox mktemp -d /tmp/t40-sysupgrade.XXXXXX) || return 1
	trap "rm -rf '$tmpdir'" EXIT HUP INT TERM

	fit_img="$tmpdir/kernel.itb"
	tar x${tar_opt}f "$tar_file" "${board_dir}/kernel" -O > "$fit_img" || return 1

	echo "Updating boot FIT in /dev/$bootpart..."
	mount -t ext2 -o rw,noatime "/dev/$bootpart" /mnt 2>&1 || {
		echo "Unable to mount T40 boot partition"
		return 1
	}
	# Make sure the new FIT fits alongside the old one before overwriting rootfs.
	export T40_ROOT_DEV="/dev/$rootpart"
	[ ! -d /mnt/kernel_T20_T40_prod.itb ] &&
		rm -f /mnt/kernel_T20_T40_prod.itb.new &&
		cp -f "$fit_img" /mnt/kernel_T20_T40_prod.itb.new && sync && (
		echo "Writing squashfs rootfs to $T40_ROOT_DEV..."
		set -o pipefail
		tar x${tar_opt}f "$tar_file" "${board_dir}/root" -O |
			dd of="$T40_ROOT_DEV" bs=512k conv=fsync
	) || {
		rm -f /mnt/kernel_T20_T40_prod.itb.new
		umount /mnt
		return 1
	}
	mv -f /mnt/kernel_T20_T40_prod.itb.new /mnt/kernel_T20_T40_prod.itb || {
		umount /mnt
		return 1
	}
	sync || {
		umount /mnt
		return 1
	}
	umount /mnt || return 1
	if [ -z "$UPGRADE_BACKUP" ] && [ "$T40_ROOTFS_BLOCKS" ]; then
		dd if=/dev/zero of="$T40_ROOT_DEV" bs=512 seek=$T40_ROOTFS_BLOCKS count=8 || return 1
	fi
	sync || return 1
	rm -rf "$tmpdir"
	trap - EXIT HUP INT TERM
}

platform_copy_config_sdboot() {
	local diskdev partdev parttype=ext4

	export_bootdevice && export_partdevice diskdev 0 || {
		echo "Unable to determine upgrade device"
		return 1
	}

	if export_partdevice partdev 1; then
		mount -t $parttype -o rw,noatime "/dev/$partdev" /mnt 2>&1
		echo "Saving config backup..."
		cp -af "$UPGRADE_BACKUP" "/mnt/$BACKUP_FILE"
		umount /mnt
	fi
}
platform_copy_config() {
	local board=$(board_name)

	case "$board" in
	watchguard,firebox-t20|\
	watchguard,firebox-t40)
		echo "Saving config backup..."
		[ "$T40_ROOT_DEV" -a "$T40_ROOTFS_BLOCKS" ] || {
			echo "Unable to determine T40 config destination"
			return 1
		}
		dd if="$UPGRADE_BACKUP" of="$T40_ROOT_DEV" bs=512 seek=$T40_ROOTFS_BLOCKS conv=fsync || {
			echo "Unable to save T40 config backup"
			return 1
		}
		;;
	fsl,ls1012a-frwy-sdboot | \
	fsl,ls1021a-iot-sdboot | \
	fsl,ls1021a-twr-sdboot | \
	fsl,ls1028a-rdb-sdboot | \
	fsl,ls1043a-rdb-sdboot | \
	fsl,ls1046a-frwy-sdboot | \
	fsl,ls1046a-rdb-sdboot | \
	fsl,ls1088a-rdb-sdboot | \
	fsl,lx2160a-rdb-sdboot)
		platform_copy_config_sdboot
		;;
	esac
}
platform_check_image() {
	local board=$(board_name)

	case "$board" in
	watchguard,firebox-t20|\
	watchguard,firebox-t40)
		local tar_opt="$(identify_if_gzip "$1")"
		local board_dir="sysupgrade-${board//,/_}"

		nand_do_platform_check "$board" "$1" || return 74
		t40_get_image_sizes "$1" "$tar_opt" "$board_dir" || return 74
		[ "$(identify_tar "$1" "${tar_opt}cat" "$board_dir/kernel")" = fit ] &&
			[ "$(identify_tar "$1" "${tar_opt}cat" "$board_dir/root")" = squashfs ] || {
			echo "Invalid T40 FIT or SquashFS"
			return 74
		}
		t40_check_space || return 74
		return 0
		;;
	traverse,ten64)
		nand_do_platform_check "ten64-mtd" $1
		return $?
		;;
	fsl,ls1012a-frdm | \
	fsl,ls1012a-frwy-sdboot | \
	fsl,ls1012a-rdb | \
	fsl,ls1021a-iot-sdboot | \
	fsl,ls1021a-twr | \
	fsl,ls1021a-twr-sdboot | \
	fsl,ls1028a-rdb | \
	fsl,ls1028a-rdb-sdboot | \
	fsl,ls1043a-rdb | \
	fsl,ls1043a-rdb-sdboot | \
	fsl,ls1046a-frwy | \
	fsl,ls1046a-frwy-sdboot | \
	fsl,ls1046a-rdb | \
	fsl,ls1046a-rdb-sdboot | \
	fsl,ls1088a-rdb | \
	fsl,ls1088a-rdb-sdboot | \
	fsl,ls2088a-rdb | \
	fsl,lx2160a-rdb | \
	fsl,lx2160a-rdb-sdboot)
		return 0
		;;
	*)
		echo "Sysupgrade is not currently supported on $board"
		;;
	esac

	return 1
}
platform_do_upgrade() {
	local board=$(board_name)

	# Force the creation of fw_printenv.lock
	mkdir -p /var/lock
	touch /var/lock/fw_printenv.lock

	case "$board" in
	traverse,ten64)
		platform_do_upgrade_traverse_slotubi "${1}"
		;;
	watchguard,firebox-t20|\
	watchguard,firebox-t40)
		# do_stage2 would otherwise continue with platform_copy_config.
		platform_do_upgrade_t40 "${1}" || exit 1
		;;
	fsl,ls1012a-frdm | \
	fsl,ls1012a-rdb | \
	fsl,ls1021a-twr | \
	fsl,ls1028a-rdb | \
	fsl,ls1043a-rdb | \
	fsl,ls1046a-frwy | \
	fsl,ls1046a-rdb | \
	fsl,ls1088a-rdb | \
	fsl,ls2088a-rdb | \
	fsl,lx2160a-rdb)
		PART_NAME=firmware
		default_do_upgrade "$1"
		;;
	fsl,ls1012a-frwy-sdboot | \
	fsl,ls1021a-iot-sdboot | \
	fsl,ls1021a-twr-sdboot | \
	fsl,ls1028a-rdb-sdboot | \
	fsl,ls1043a-rdb-sdboot | \
	fsl,ls1046a-frwy-sdboot | \
	fsl,ls1046a-rdb-sdboot | \
	fsl,ls1088a-rdb-sdboot | \
	fsl,lx2160a-rdb-sdboot)
		platform_do_upgrade_sdboot "$1"
		return 0
		;;
	*)
		echo "Sysupgrade is not currently supported on $board"
		;;
	esac
}
