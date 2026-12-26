# shellcheck shell=sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Teltonika RUTX dual-boot (A/B) sysupgrade.
#
# The SPI-NAND holds two 128 MiB UBI slots. The factory U-Boot reads the
# QCA dual-boot info from 0:BOOTCONFIG/0:BOOTCONFIG1 and swaps the DT labels
# of the slots, so the slot it booted is always called "rootfs" and the other
# one "rootfs_1". We flash "rootfs_1" and only select it in the "rootfs" entry
# with qca-bootconfig once image and config are written. Any failure before
# that reboots into the untouched running slot.
#
# Slot 0 is the lower half of the NAND, slot 1 the upper half. The running
# slot is taken from the offset of "rootfs", not from the stored boot choice,
# which can have been changed since boot.

teltonika_log() {
	echo "teltonika: $*"
	echo "teltonika: $*" 2>/dev/null > /dev/kmsg
	return 0
}

# print the slot (0 or 1) the running system was booted from
teltonika_rutx_running_slot() {
	local rootfs_off rootfs_1_off

	rootfs_off="$(cat "/sys/class/mtd/mtd$(find_mtd_index rootfs)/offset" 2>/dev/null)"
	rootfs_1_off="$(cat "/sys/class/mtd/mtd$(find_mtd_index rootfs_1)/offset" 2>/dev/null)"
	[ -n "$rootfs_off" ] && [ -n "$rootfs_1_off" ] || return 1
	[ "$rootfs_off" != "$rootfs_1_off" ] || return 1

	if [ "$rootfs_off" -lt "$rootfs_1_off" ]; then
		echo 0
	else
		echo 1
	fi
}

teltonika_rutx_dualboot_usable() {
	command -v qca-bootconfig > /dev/null || {
		teltonika_log "qca-bootconfig not installed"
		return 1
	}
	[ -n "$(find_mtd_index rootfs_1)" ] || {
		teltonika_log "no rootfs_1 partition"
		return 1
	}
	# U-Boot labels the booted slot "rootfs", so the running UBI must be
	# attached there and the other slot must be unused.
	[ -n "$(nand_find_ubi rootfs)" ] || {
		teltonika_log "running UBI is not on rootfs"
		return 1
	}
	[ -z "$(nand_find_ubi rootfs_1)" ] || {
		teltonika_log "rootfs_1 is attached, not touching it"
		return 1
	}
	qca-bootconfig get rootfs > /dev/null || {
		teltonika_log "no usable dual-boot info"
		return 1
	}
	teltonika_rutx_running_slot > /dev/null || {
		teltonika_log "cannot tell the running slot"
		return 1
	}
}

teltonika_rutx_do_upgrade() {
	local file="$1"
	local mtdnum running saved

	if ! teltonika_rutx_dualboot_usable; then
		teltonika_log "dual-boot not usable, upgrading the running slot"
		CI_UBIPART="rootfs"
		nand_do_upgrade "$file"
	fi

	running="$(teltonika_rutx_running_slot)" || nand_do_upgrade_failed
	saved="$(qca-bootconfig get rootfs)" || nand_do_upgrade_failed

	# The stored boot choice must point to the running slot while the other
	# one is erased, so that a failed upgrade boots the running system.
	if [ "$saved" != "$running" ]; then
		teltonika_log "boot choice $saved differs from running slot $running, resetting"
		qca-bootconfig set rootfs "$running" || nand_do_upgrade_failed
	fi

	teltonika_log "upgrading inactive slot rootfs_1 (slot $((1 - running)))"
	sync

	# start from an empty UBI so no foreign volumes eat the space
	mtdnum="$(find_mtd_index rootfs_1)"
	ubiformat "/dev/mtd$mtdnum" -y || nand_do_upgrade_failed

	CI_UBIPART="rootfs_1"
	nand_do_flash_file "$file" || nand_do_upgrade_failed
	nand_do_restore_config || nand_do_upgrade_failed

	qca-bootconfig set rootfs $((1 - running)) || nand_do_upgrade_failed
	teltonika_log "rootfs primaryboot $running -> $((1 - running))"

	sync
	echo "sysupgrade successful"
	umount -a
	reboot -f
}
