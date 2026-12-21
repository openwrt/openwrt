# AOSP bootloader_message: command[32], status[32], recovery[768]
X98H_BCB_CMD_LEN=32
X98H_BCB_RECOVERY_LEN=768
# AOSP bootloader_control in misc: magic at 4, slot_info[0] at 12, bit 7 successful_boot
X98H_AB_OFFSET=2048
X98H_AB_MAGIC_OFFSET=$((X98H_AB_OFFSET + 4))
X98H_AB_SLOT_A_OFFSET=$((X98H_AB_OFFSET + 12))
X98H_AB_SUCCESSFUL_BOOT=128
X98H_AVB_FOOTER_LEN=64

x98h_emmc_disk() {
	local dev

	for dev in /sys/block/mmcblk*; do
		[ "$(cat "$dev/device/type" 2>/dev/null)" = MMC ] || continue
		[ -n "$(find_mmc_part userdata "${dev##*/}")" ] || continue
		echo "${dev##*/}"
		return 0
	done

	return 1
}

x98h_part_size() { # <disk> <partname>
	local part

	part="$(find_mmc_part "$2" "$1")"
	[ -n "$part" ] || return 1
	echo $(($(cat "/sys/class/block/${part##*/}/size") * 512))
}

x98h_slot_a_successful() { # <disk>
	local misc meta

	misc="$(find_mmc_part misc "$1")"
	[ -n "$misc" ] || return 1
	[ "$(dd if="$misc" bs=1 skip=$X98H_AB_MAGIC_OFFSET count=4 \
		2>/dev/null)" = BCAB ] || return 1
	meta="$(dd if="$misc" bs=1 skip=$X98H_AB_SLOT_A_OFFSET count=1 \
		2>/dev/null | hexdump -v -e '1/1 "%u"')"
	[ $((meta & X98H_AB_SUCCESSFUL_BOOT)) -ne 0 ]
}

x98h_stock_image() { # <file> <disk>
	local size

	[ "$(dd if="$1" bs=8 count=1 2>/dev/null)" = "ANDROID!" ] || return 1
	size="$(wc -c < "$1")"
	[ "$size" -eq "$(x98h_part_size "$2" boot_a)" ] || return 1
	[ "$(dd if="$1" bs=1 skip=$((size - X98H_AVB_FOOTER_LEN)) count=4 \
		2>/dev/null)" = AVBf ]
}

x98h_bcb_set() { # <misc> <command> <recovery>
	local bcb=/tmp/x98h-bcb

	printf '%s' "$2" | dd of="$bcb" bs=$X98H_BCB_CMD_LEN count=1 conv=sync \
		2>/dev/null
	dd if=/dev/zero bs=$X98H_BCB_CMD_LEN count=1 2>/dev/null >> "$bcb"
	printf '%s' "$3" | dd bs=$X98H_BCB_RECOVERY_LEN count=1 conv=sync \
		2>/dev/null >> "$bcb"
	dd if="$bcb" of="$1" bs=$((2 * X98H_BCB_CMD_LEN + X98H_BCB_RECOVERY_LEN)) \
		count=1 conv=notrunc,fsync 2>/dev/null
}

x98h_booted_from_emmc() {
	[ "$(cmdline_get_var root)" = PARTLABEL=userdata ]
}

x98h_board_dir() { # <file>
	tar tf "$1" 2>/dev/null | grep -m 1 '^sysupgrade-.*/$'
}

x98h_emmc_image() { # <file>
	[ "$(dd if="$1" bs=8 count=1 2>/dev/null)" = "ANDROID!" ] ||
		[ -n "$(x98h_board_dir "$1")" ]
}

x98h_check_card_image() {
	x98h_emmc_image "$1" && {
		v "Booted from the microSD card: sysupgrade upgrades the card with the sdcard image"
		v "Installing OpenWrt to the eMMC or restoring stock from a card boot is a manual step"
		return 1
	}

	legacy_sdcard_check_image "$1"
}

x98h_check_image() {
	local disk board_dir size

	x98h_booted_from_emmc || {
		x98h_check_card_image "$1"
		return
	}

	disk="$(x98h_emmc_disk)" || {
		v "Unable to find the eMMC holding the userdata partition"
		return 1
	}

	x98h_slot_a_successful "$disk" ||
		v "misc: slot a is not marked as successfully booted"

	if x98h_stock_image "$1" "$disk"; then
		v "Stock boot image: boot_a is restored and the stock recovery wipes userdata"
		return 0
	fi

	board_dir="$(x98h_board_dir "$1")"
	[ -n "$board_dir" ] || {
		v "Image is neither a sysupgrade tar nor a stock boot image"
		return 1
	}

	[ "$(tar xf "$1" "${board_dir}kernel" -O 2>/dev/null |
		dd bs=8 count=1 2>/dev/null)" = "ANDROID!" ] || {
		v "Kernel is not an Android boot image"
		return 1
	}

	size="$(tar xf "$1" "${board_dir}kernel" -O 2>/dev/null | wc -c)"
	[ "$size" -le "$(x98h_part_size "$disk" boot_a)" ] || {
		v "Kernel does not fit boot_a"
		return 1
	}

	[ "$(tar xf "$1" "${board_dir}root" -O 2>/dev/null |
		dd bs=4 count=1 2>/dev/null)" = hsqs ] || {
		v "Root filesystem is not squashfs"
		return 1
	}
}

x98h_stock_restore() { # <file> <disk>
	local boot data misc

	boot="$(find_mmc_part boot_a "$2")"
	data="$(find_mmc_part userdata "$2")"
	misc="$(find_mmc_part misc "$2")"
	[ -n "$boot" ] && [ -n "$data" ] && [ -n "$misc" ] || return 1

	X98H_STOCK_RESTORE=1
	dd if="$1" of="$boot" bs=1M conv=fsync || return 1
	dd if=/dev/zero of="$data" bs=512 count=8 conv=fsync
	x98h_bcb_set "$misc" boot-recovery "recovery
--wipe_data
"
}

x98h_do_upgrade() {
	local disk

	x98h_booted_from_emmc || {
		legacy_sdcard_do_upgrade "$1"
		return
	}

	disk="$(x98h_emmc_disk)" || return 1

	if x98h_stock_image "$1" "$disk"; then
		x98h_stock_restore "$1" "$disk"
		return $?
	fi

	CI_ROOTDEV="$disk"
	CI_KERNPART=boot_a
	CI_ROOTPART=userdata
	emmc_do_upgrade "$1"
}

platform_check_image() {
	case "$(board_name)" in
	amediatech,x98h)
		x98h_check_image "$1"
		;;
	*)
		legacy_sdcard_check_image "$1"
		;;
	esac
}

platform_copy_config() {
	local partdev

	case "$(board_name)" in
	amediatech,x98h)
		x98h_booted_from_emmc && {
			[ -n "$X98H_STOCK_RESTORE" ] || emmc_copy_config
			return
		}
		;;
	esac

	if export_partdevice partdev 1; then
		mount -t vfat -o rw,noatime "/dev/$partdev" /mnt
		cp -af "$UPGRADE_BACKUP" "/mnt/$BACKUP_FILE"
		umount /mnt
	fi
}

platform_do_upgrade() {
	case "$(board_name)" in
	amediatech,x98h)
		x98h_do_upgrade "$1"
		;;
	*)
		legacy_sdcard_do_upgrade "$1"
		;;
	esac
}
