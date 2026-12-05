#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Copyright (C) 2024 OpenWrt.org
#
# Generate a fwupgrade.cfg for Datto IPQ807x access points.  These boards
# boot a Datto U-Boot whose "flashit" command fetches fwupgrade.cfg over
# TFTP (driven by ap51-flash) and, for each section, writes the referenced
# file to "flashaddr" on the raw SPI-NOR and runs "cmd_success".  The boot
# loader then validates the kernel and rootfs via the datchk MD5 checksums
# stored in the U-Boot environment, so cmd_success programs those too.

usage() {
	echo "Usage: $0 <AP840> <out file path> <kernel path> <rootfs path>"
	rm -f "$CFG_OUT"
	exit 1
}

[ "$#" -lt 4 ] && usage

CE_TYPE=$1
CFG_OUT=$2
KERNEL_PATH=$3
ROOTFS_PATH=$4

case "$CE_TYPE" in
	AP840)
		# active slot 1: 0:HLOS and rootfs partitions
		KERNEL_FLASH_ADDR=0x400000
		ROOTFS_FLASH_ADDR=0xa00000
		# size of the 0:HLOS (kernel) partition
		HLOS_SIZE=0x600000
		ERASE_SIZE=0x10000
		;;
	*)
		echo "Error - unsupported ce type: $CE_TYPE"
		usage
		;;
esac

# kernel: the FIT image is written verbatim and checksummed whole
KERNEL_SIZE=$(stat -c%s "$KERNEL_PATH")
KERNEL_MD5=$(mkhash md5 "$KERNEL_PATH")
KERNEL_SHA256=$(mkhash sha256 "$KERNEL_PATH")
KERNEL_PART_SIZE=$(( (KERNEL_SIZE + ERASE_SIZE - 1) / ERASE_SIZE * ERASE_SIZE ))

# rootfs: the datchk checksum excludes the 4-byte appended EOF marker
ROOTFS_SIZE=$(stat -c%s "$ROOTFS_PATH")
ROOTFS_CHECK_SIZE=$((ROOTFS_SIZE - 4))
ROOTFS_MD5=$(head -c "$ROOTFS_CHECK_SIZE" "$ROOTFS_PATH" | mkhash md5)
ROOTFS_MD5_FULL=$(mkhash md5 "$ROOTFS_PATH")
ROOTFS_SHA256=$(mkhash sha256 "$ROOTFS_PATH")
ROOTFS_PART_SIZE=$((HLOS_SIZE - KERNEL_PART_SIZE))

# Assemble the single-line "cmd_success" commands the boot loader runs
# after flashing each section (the datchk validation env).
KERNEL_CMD="setenv bootseq 1,2;"
KERNEL_CMD="$KERNEL_CMD setenv kernel_size_1 $(printf '0x%08x' $KERNEL_PART_SIZE);"
KERNEL_CMD="$KERNEL_CMD setenv vmlinux_start_addr $KERNEL_FLASH_ADDR;"
KERNEL_CMD="$KERNEL_CMD setenv vmlinux_size $(printf '0x%08x' $KERNEL_SIZE);"
KERNEL_CMD="$KERNEL_CMD setenv vmlinux_checksum $KERNEL_MD5; saveenv"

ROOTFS_CMD="setenv rootfs_size_1 $(printf '0x%08x' $ROOTFS_PART_SIZE);"
ROOTFS_CMD="$ROOTFS_CMD setenv rootfs_start_addr $ROOTFS_FLASH_ADDR;"
ROOTFS_CMD="$ROOTFS_CMD setenv rootfs_size $(printf '0x%x' $ROOTFS_CHECK_SIZE);"
ROOTFS_CMD="$ROOTFS_CMD setenv rootfs_checksum $ROOTFS_MD5; saveenv"

cat << EOF > "$CFG_OUT"
[vmlinux]
filename=kernel
md5sum=$KERNEL_MD5
filemd5sum=$KERNEL_MD5
filesha256sum=$KERNEL_SHA256
flashaddr=$KERNEL_FLASH_ADDR
checksize=0x0
cmd_success=$KERNEL_CMD
cmd_fail=reset

[rootfs]
filename=rootfs
md5sum=$ROOTFS_MD5
filemd5sum=$ROOTFS_MD5_FULL
filesha256sum=$ROOTFS_SHA256
flashaddr=$ROOTFS_FLASH_ADDR
checksize=$(printf '0x%x' $ROOTFS_CHECK_SIZE)
cmd_success=$ROOTFS_CMD
cmd_fail=reset
EOF
