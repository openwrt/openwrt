REQUIRE_IMAGE_METADATA=1
RAMFS_COPY_BIN="$RAMFS_COPY_BIN nanddump"

CSMI_SB_MAGIC=0x44113761
CSMI_SB_SIZE=3942
ALMONDPLUS_IMAGE_DIR=sysupgrade-securifi_almondplus

csmi_u32() {
	printf "\\$(printf %03o $(($1 & 255)))\\$(printf %03o $((($1 >> 8) & 255)))\\$(printf %03o $((($1 >> 16) & 255)))\\$(printf %03o $((($1 >> 24) & 255)))"
}

csmi_zero() {
	[ "$1" -gt 0 ] && dd if=/dev/zero bs="$1" count=1 2>/dev/null
}

csmi_str() {
	printf '%s' "$1"
	csmi_zero $(($2 - ${#1}))
}

csmi_hex() {
	local h="$1"

	while [ -n "$h" ]; do
		printf "\\$(printf %03o 0x${h%${h#??}})"
		h=${h#??}
	done
}

csmi_entry() {
	local idx="$1" name="$2" md5="$3" size="$4" sizestr="$5" offstr="$6"
	local type="$7" typename="$8" flag="$9" mount="${10}"

	[ "$idx" = 0 ] && csmi_u32 0 || csmi_u32 $((0x66 + idx * 0x100))
	csmi_str "$name" 32
	csmi_hex "${md5:-00000000000000000000000000000000}"
	csmi_u32 "${size:-0}"
	csmi_str "$sizestr" 32
	csmi_str "$offstr" 32
	csmi_u32 "$type"
	csmi_str "$typename" 32
	csmi_u32 "${flag:-0}"
	csmi_str "$mount" 96
}

almondplus_sb_body() {
	csmi_u32 5
	csmi_zero 64
	printf '\017'
	csmi_u32 0x66
	csmi_zero 1
	csmi_entry 0 uboot-env0 "$SB_ENV0_MD5" "$SB_ENV0_SIZE" 1024K 0x00100000 4 data
	csmi_entry 1 uboot-env1 "$SB_ENV1_MD5" "$SB_ENV1_SIZE" 1024K 0x00300000 4 data
	csmi_entry 2 sb0 "" "" 1024K 0x00400000 4 data
	csmi_entry 3 sb1 "" "" 1024K 0x00500000 4 data
	csmi_entry 4 kernel "$SB_KERNEL_MD5" "$SB_KERNEL_SIZE" 6144K 0x03A00000 1 uimage 1
	csmi_entry 5 rootfs "$SB_ROOTFS_MD5" "$SB_ROOTFS_SIZE" 47104K 0x04000000 2 uimage
	csmi_entry 6 kernel_standby "$SB_KERNEL_STANDBY_MD5" "$SB_KERNEL_STANDBY_SIZE" 6144K 0x00600000 1 uimage
	csmi_entry 7 rootfs_standby "$SB_ROOTFS_STANDBY_MD5" "$SB_ROOTFS_STANDBY_SIZE" 47104K 0x00C00000 2 uimage
	csmi_entry 8 rootfs_data "" "" 16384K 0x6E00000 4 data
	csmi_entry 9 log "" "" 1024K 0x07E00000 4 data 0 /log
	csmi_entry 10 cal "" "" 1024K 0x07F00000 4 data 0 /cal
	csmi_entry 11 man "" "" 1024K 0x08000000 4 data 0 /man
	csmi_entry 12 Almond_Data "" "" 5120K 0x08100000 4 data 0 /data
	csmi_entry 13 uboot0 "$SB_UBOOT0_MD5" "$SB_UBOOT0_SIZE" 896K 0x20000 4 data
	csmi_entry 14 uboot1 "$SB_UBOOT1_MD5" "$SB_UBOOT1_SIZE" 1024K 0x00200000 4 data
	csmi_zero 4
}

almondplus_file_md5() {
	local md5

	md5=$(md5sum < "$1") || return 1
	echo "${md5%% *}"
}

almondplus_sb_image() {
	local body="$1.body"
	local md5

	almondplus_sb_body > "$body" || return 1
	md5=$(almondplus_file_md5 "$body") || return 1
	{
		csmi_u32 $CSMI_SB_MAGIC
		csmi_u32 $CSMI_SB_SIZE
		csmi_hex "$md5"
		cat "$body"
	} > "$1" || return 1
	rm -f "$body"
}

almondplus_check_boot_nand() {
	local mtd="$1" name="$2" bad_blocks

	# CSMI descriptors refer to fixed flash offsets. Require known-good
	# raw boot partitions before relying on the stock loader.
	if [ -n "$mtd" ] &&
	   read -r bad_blocks < "/sys/class/mtd/mtd$mtd/bad_blocks" &&
	   [ "$bad_blocks" = 0 ]; then
		return 0
	fi

	echo "Cannot verify a bad-block-free $name partition" >&2
	return 1
}

almondplus_read_nand() {
	local mtd="$1" size="$2" dest="$3"

	nanddump --quiet --omitoob --bb=skipbad --length "$size" \
		"/dev/mtd$mtd" > "$dest" || return 1
	[ "$(wc -c < "$dest")" -eq "$size" ]
}

almondplus_nand_md5() {
	local mtd="$1" name="$2" size="$3" work="$4"

	almondplus_read_nand "$mtd" "$size" "$work" || return 1
	almondplus_check_boot_nand "$mtd" "$name" || return 1
	almondplus_file_md5 "$work"
}

almondplus_prepare_sb0() (
	set -o pipefail
	local mtd="$1" sb="$2" magic size flag md5

	rm -f "$sb.new" || return 1
	[ -n "$mtd" ] || return 1
	almondplus_read_nand "$mtd" "$CSMI_SB_SIZE" "$sb" || return 1
	magic=$(dd if="$sb" bs=4 count=1 2>/dev/null | hexdump -e '1/4 "%08x"')
	[ "$magic" = "44113761" ] || return 1
	size=$(dd if="$sb" bs=4 skip=1 count=1 2>/dev/null | hexdump -e '1/4 "%u"')
	[ "$size" = "$CSMI_SB_SIZE" ] || return 1
	md5=$(dd if="$sb" bs=1 skip=24 2>/dev/null | md5sum) || return 1
	md5=${md5%% *}
	[ "$(dd if="$sb" bs=1 skip=8 count=16 2>/dev/null | hexdump -v -e '16/1 "%02x"')" = "$md5" ] || {
		echo "sb0 checksum mismatch, refusing to rewrite it"
		return 1
	}
	flag=$(dd if="$sb" bs=1 skip=24 count=1 2>/dev/null | hexdump -e '1/1 "%d"') || return 1
	[ -n "$flag" ] || return 1
	[ $((flag & 4)) -ne 0 ] || return 0
	flag=$(((flag & ~4) | 2))
	{
		dd if="$sb" bs=1 skip=25 count=$((CSMI_SB_SIZE - 25)) 2>/dev/null
	} > "$sb.tail" || return 1
	{
		printf "\\$(printf %03o $flag)"
		cat "$sb.tail"
	} > "$sb.body" || return 1
	md5=$(almondplus_file_md5 "$sb.body") || return 1
	{
		csmi_u32 $CSMI_SB_MAGIC
		csmi_u32 $CSMI_SB_SIZE
		csmi_hex "$md5"
		cat "$sb.body"
	} > "$sb.new" || return 1
	[ "$(wc -c < "$sb.new")" -eq "$CSMI_SB_SIZE" ] || return 1
	rm -f "$sb" "$sb.tail" "$sb.body"
)

almondplus_fix_sb0() {
	local mtd="$1" sb="$2" readback="$3" md5 actual try

	[ -f "$sb" ] || return 0
	md5=$(almondplus_file_md5 "$sb") || return 1
	for try in 1 2 3; do
		almondplus_check_boot_nand "$mtd" sb0 || return 1
		if mtd write "$sb" sb0 &&
		   actual=$(almondplus_nand_md5 "$mtd" sb0 "$CSMI_SB_SIZE" "$readback") &&
		   [ "$actual" = "$md5" ]; then
			return 0
		fi
		echo "sb0 could not be written and verified (attempt $try)"
	done
	echo "sb0 could not be verified, U-Boot may fail to boot"
	return 1
}

almondplus_image_size() (
	set -o pipefail
	tar xOf "$1" "$ALMONDPLUS_IMAGE_DIR/$2" | wc -c
)

almondplus_root_size() {
	local file="$1" size

	size=$(almondplus_image_size "$file" root) || return 1
	[ "$size" -ge 96 ] || return 1
	[ "$(identify_tar "$file" cat "$ALMONDPLUS_IMAGE_DIR/root")" = squashfs ] ||
		return 1

	# SquashFS stores its little-endian bytes_used at offset 40. The
	# sysupgrade tar can contain padding after the filesystem.
	set -- $(tar xOf "$file" "$ALMONDPLUS_IMAGE_DIR/root" 2>/dev/null |
		dd bs=8 skip=5 count=1 2>/dev/null | hexdump -e '2/4 "%u "')
	[ "$#" -eq 2 ] && [ "$2" -eq 0 ] &&
		[ "$1" -ge 96 ] && [ "$1" -le "$size" ] || return 1
	echo "$size"
}

almondplus_check_kernel_size() {
	[ "$1" -gt 0 ] && [ "$1" -le $((6144 * 1024)) ] || {
		echo "kernel missing or larger than the 6 MiB kernel partition" >&2
		return 1
	}
}

almondplus_ubi_number() {
	local n

	read -r n < "$1" || return 1
	case "$n" in
		''|*[!0-9]*|0?*|??????????*) return 1 ;;
	esac
	echo "$n"
}

almondplus_check_space() {
	local size="$1" ubi="$2" dir="/sys/class/ubi/$2"
	local leb free vol count name bad reserve need limit backup slots total
	local data=24

	# The kernel lives on raw NAND. Only reuse rootfs and rootfs_data.
	[ -n "$ubi" ] && [ "$CI_ROOTPART" = rootfs ] &&
		[ "$CI_KERNPART" = kernel ] &&
		[ "${CI_KERN_UBIPART:-$CI_UBIPART}" = "$CI_UBIPART" ] &&
		[ "${CI_ROOT_UBIPART:-$CI_UBIPART}" = "$CI_UBIPART" ] &&
		[ "${CI_DATA_UBIPART:-$CI_UBIPART}" = "$CI_UBIPART" ] || return 1
	[ -z "$(nand_find_volume "$ubi" "$CI_KERNPART")" ] || return 1
	leb=$(almondplus_ubi_number "$dir/eraseblock_size") || return 1
	[ "$leb" -gt 0 ] || return 1
	free=$(almondplus_ubi_number "$dir/avail_eraseblocks") || return 1
	total=$(almondplus_ubi_number "$dir/max_vol_count") || return 1
	count=$(almondplus_ubi_number "$dir/volumes_count") || return 1
	slots=$((total - count))
	for name in "$CI_ROOTPART" rootfs_data; do
		vol=$(nand_find_volume "$ubi" "$name")
		[ -n "$vol" ] || continue
		count=$(almondplus_ubi_number "/sys/class/ubi/$vol/reserved_ebs") || return 1
		free=$((free + count))
		slots=$((slots + 1))
	done

	# UBI replenishes its bad block reserve on volume removal.
	# 512 MiB at 128 KiB per PEB gives 4096 PEBs. The target reserves
	# 20 per 1024 PEBs across the full chip, including non-UBI areas.
	bad=$(almondplus_ubi_number "$dir/bad_peb_count") || return 1
	reserve=$(almondplus_ubi_number "$dir/reserved_for_bad") || return 1
	[ $((bad + reserve)) -ge 80 ] || free=$((free - 80 + bad + reserve))

	# Leave more than the UBIFS minimum (17 LEBs), plus the backup.
	if [ -n "$UPGRADE_BACKUP" ]; then
		backup=$(wc -c < "$UPGRADE_BACKUP") || return 1
		data=$((data + (backup + leb - 1) / leb))
	fi
	limit=$(fw_printenv -n rootfs_data_max 2>/dev/null) || limit=
	if [ -n "$limit" ]; then
		case "$limit" in
			0x?*) case "${limit#0x}" in *[!0-9a-fA-F]*) return 1 ;; esac ;;
			*[!0-9]*|0?*) return 1 ;;
		esac
		[ $(((limit + leb - 1) / leb)) -ge "$data" ] || return 1
	fi
	need=$(((size + leb - 1) / leb + data))
	if [ "${UPGRADE_OPT_ADD_PROVISIONING:-0}" -gt 0 ] &&
	   [ -z "$(nand_find_volume "$ubi" provisioning)" ]; then
		[ ! -d "/sys/class/ubi/${ubi}_$((total - 1))" ] || return 1
		need=$((need + (131072 + leb - 1) / leb))
		slots=$((slots - 1))
	fi
	[ "$slots" -ge 2 ] && [ "$free" -ge "$need" ] || {
		echo "not enough UBI space for rootfs and data ($free of $need LEBs)" >&2
		return 1
	}
}

almondplus_write_root() {
	local file="$1" size="$2" ubipart="${CI_ROOT_UBIPART:-$CI_UBIPART}"
	local ubidev volume mtd

	# Attach existing UBI explicitly so an attach failure aborts the upgrade.
	ubidev=$(nand_find_ubi "$ubipart")
	if [ -z "$ubidev" ]; then
		mtd=$(find_mtd_index "$ubipart")
		[ -n "$mtd" ] && ubiattach -m "$mtd" || return 1
		ubidev=$(nand_find_ubi "$ubipart")
		[ -n "$ubidev" ] || return 1
	fi

	# This board owns the raw kernel partition. Prepare only UBI volumes.
	almondplus_check_space "$size" "$ubidev" || return 1
	nand_upgrade_prepare_ubi "$size" squashfs "" || return 1
	volume=$(nand_find_volume "$ubidev" "$CI_ROOTPART")
	[ -n "$volume" ] || return 1
	(
		set -o pipefail
		tar xOf "$file" "$ALMONDPLUS_IMAGE_DIR/root" |
			ubiupdatevol "/dev/$volume" -s "$size" -
	)
}

almondplus_upgrade() {
	local file="$1" work="$2"
	local kernel="$work/kernel" sb0="$work/sb0" sb1="$work/sb1"
	local readback="$work/readback"
	local size mtd sb0_mtd sb1_mtd md5 actual

	size=$(almondplus_root_size "$file") || return 1
	tar xOf "$file" "$ALMONDPLUS_IMAGE_DIR/kernel" > "$kernel" || return 1
	SB_KERNEL_SIZE=$(wc -c < "$kernel")
	almondplus_check_kernel_size "$SB_KERNEL_SIZE" || return 1
	SB_KERNEL_MD5=$(almondplus_file_md5 "$kernel") || return 1

	# Validate and prepare both CSMI descriptors before any flash write.
	sb0_mtd=$(find_mtd_index sb0)
	sb1_mtd=$(find_mtd_index sb1)
	mtd=$(find_mtd_index kernel)
	command -v nanddump >/dev/null || {
		echo "nanddump is required to verify Almond+ boot partitions" >&2
		return 1
	}
	almondplus_check_boot_nand "$mtd" kernel || return 1
	almondplus_check_boot_nand "$sb0_mtd" sb0 || return 1
	almondplus_check_boot_nand "$sb1_mtd" sb1 || return 1
	almondplus_prepare_sb0 "$sb0_mtd" "$sb0" || return 1
	almondplus_sb_image "$sb1" || return 1
	[ "$(wc -c < "$sb1")" -eq "$CSMI_SB_SIZE" ] || return 1

	md5=$(almondplus_file_md5 "$sb1") || return 1

	# Leave the boot partitions alone if the UBI update fails.
	almondplus_write_root "$file" "$size" || return 1
	mtd write "$kernel" kernel || return 1
	if ! actual=$(almondplus_nand_md5 "$mtd" kernel "$SB_KERNEL_SIZE" "$readback") ||
	   [ "$actual" != "$SB_KERNEL_MD5" ]; then
		echo "kernel readback mismatch, not updating the superblock"
		return 1
	fi

	mtd write "$sb1" sb1 || return 1
	if ! actual=$(almondplus_nand_md5 "$sb1_mtd" sb1 "$CSMI_SB_SIZE" "$readback") ||
	   [ "$actual" != "$md5" ]; then
		echo "sb1 readback mismatch, not changing the active superblock"
		return 1
	fi
	almondplus_fix_sb0 "$sb0_mtd" "$sb0.new" "$readback"
}

platform_check_image() {
	local size

	case "$(board_name)" in
	securifi,almondplus)
		size=$(almondplus_image_size "$1" kernel) || return 1
		almondplus_check_kernel_size "$size" || return 1
		size=$(almondplus_root_size "$1") || {
			echo "missing or invalid SquashFS root filesystem" >&2
			return 1
		}
		almondplus_check_space "$size" "$(nand_find_ubi "$CI_UBIPART")" || {
			echo "cannot confirm UBI capacity for Almond+ upgrade" >&2
			return 1
		}
		;;
	esac
	return 0
}

platform_do_upgrade() {
	local work

	case "$(board_name)" in
	securifi,almondplus)
		work=$(/bin/busybox mktemp -d /tmp/almondplus-upgrade.XXXXXX)
		if [ -n "$work" ]; then
			if sync && almondplus_upgrade "$1" "$work"; then
				rm -rf "$work"
				nand_do_upgrade_success
				return
			fi
			rm -rf "$work"
		fi
		nand_do_upgrade_failed
		;;
	*)
		default_do_upgrade "$1"
		;;
	esac
}
