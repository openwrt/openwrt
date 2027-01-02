# SPDX-License-Identifier: GPL-2.0-only
#
# ELECOM WRC-X1800GS: one-time migration to the enlarged
# (mtd-concat) UBI layout. The old "ubi" partition was 0x2a40000
# bytes; the new one spans firmware_p1 + firmware_p2 + firmware_p3
# and may contain leftover stock data (RAS2 / mesh / backup).
# UBI either refuses to attach (too many corrupted PEBs) or keeps
# them as "corrupted and preserved", so the whole device is
# ubiformat'ed once. ubiformat keeps erase counters of valid PEBs.

# uboot env var to track old/new layout style
ELECOM_LAYOUT_VAR="owrt_mtd_layout"
ELECOM_LAYOUT_VER="2"
ELECOM_OLD_UBI_SIZE=$((0x2a40000))

# check if uboot env has a layout v2 marker
elecom_wrc_x1800gs_uboot_layout_v2() {
	[ "$(fw_printenv -n "$ELECOM_LAYOUT_VAR" 2>/dev/null)" = "$ELECOM_LAYOUT_VER" ]
}

# check if current dts has a newer mtd layout v2
elecom_wrc_x1800gs_is_layout_v2() {
	local mtdnum="$(find_mtd_index ubi)"
	[ -n "$mtdnum" ] || return 1
	[ "$(cat /sys/class/mtd/mtd$mtdnum/size)" -gt "$ELECOM_OLD_UBI_SIZE" ]
}

# called from platform_check_image (normal context, real rootfs visible)
elecom_wrc_x1800gs_check_layout() {
    # return if kernel dts is not on layout v2
	elecom_wrc_x1800gs_is_layout_v2 || return 0
    # return if migration to layout v2 has been done already
	elecom_wrc_x1800gs_uboot_layout_v2 && return 0

	if [ "$(rootfs_type)" != "tmpfs" ]; then
		echo "UBI layout migration pending: boot the initramfs image and run sysupgrade from it."
		return 1
	fi
	return 0
}

# called from platform_do_upgrade (stage2, ramfs)
elecom_wrc_x1800gs_ubi_migrate() {
	elecom_wrc_x1800gs_is_layout_v2 || return 0
	elecom_wrc_x1800gs_uboot_layout_v2 && return 0

	local mtdnum="$(find_mtd_index ubi)"

	echo "Migrating to enlarged UBI layout: formatting mtd$mtdnum"
	nand_detach_ubi ubi || return 1
	ubiformat "/dev/mtd$mtdnum" -y || return 1
    # set u-boot env marker that UBI format has been done
	fw_setenv "$ELECOM_LAYOUT_VAR" "$ELECOM_LAYOUT_VER" || return 1
	sync
	return 0
}
