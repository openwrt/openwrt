#!/bin/sh

dr5424s_primary_cmdline() {
	local index="$1" arg mtd selected=0
	shift
	for arg in "$@"; do
		case "$arg" in
		ubi.mtd=*)
			mtd="${arg#ubi.mtd=}"
			case "${mtd%%,*}" in
			rootfs|"$index"|"/dev/mtd$index"|"/dev/mtd/$index") selected=1 ;;
			*) return 1 ;;
			esac
			;;
		esac
	done
	[ "$selected" = 1 ] && return 0

	# Without a boot selector, require a primary UBI mount or a RAM root.
	# A RAM root must not be an overlay over a different NAND volume.
	if awk '$2 == "/rom" || $2 == "/overlay" { found = 1 } END { exit !found }' /proc/mounts; then
		[ "$(cat /sys/class/ubi/ubi0/mtd_num 2>/dev/null)" = "$index" ] &&
		awk '$2 == "/overlay" && $1 == "ubi0:rootfs_data" { found = 1 }
		     $2 == "/rom" && $1 ~ /^\/dev\/ubiblock0_[0-9]+$/ { found = 1 }
		     END { exit !found }' /proc/mounts
	else
		awk '$2 == "/" && ($3 == "tmpfs" || $3 == "rootfs") { found = 1 }
		     END { exit !found }' /proc/mounts
	fi
}

dr5424s_root_mtd() {
	local index part

	index="$(find_mtd_index rootfs)"
	case "$index" in
		''|*[!0-9]*) return 1 ;;
	esac
	dr5424s_primary_cmdline "$index" $(cat /proc/cmdline) || return 1
	part="/sys/class/mtd/mtd$index"

	[ "$(cat "$part/type")" = nand ] &&
	[ "$(cat "$part/offset")" = 524288 ] &&
	[ "$(cat "$part/size")" = 107479040 ] &&
	[ "$(cat "$part/erasesize")" = 131072 ] &&
	[ "$(cat "$part/writesize")" = 2048 ] || return 1
	echo "$index"
}

dr5424s_check_archive() {
	local image="$1"
	local base="sysupgrade-wallys_dr5424s"
	local size

	size="$(wc -c < "$image")" || return 1
	[ "$size" -le $((90 * 1024 * 1024)) ] &&
	tar tf "$image" | awk -v dir="$base/" '
		$0 != dir && $0 != dir "CONTROL" && $0 != dir "kernel" && $0 != dir "root" { bad = 1 }
		{ if (++seen[$0] != 1) bad = 1 }
		END { exit (bad || NR != 4) }
	' &&
	[ -n "$(tar xOf "$image" "$base/CONTROL" 2>/dev/null)" ] &&
	[ "$(identify_tar "$image" cat "$base/kernel")" = fit ] &&
	[ "$(identify_tar "$image" cat "$base/root")" = squashfs ] &&
	nand_verify_tar_file "$image" cat
}

dr5424s_check_ubi() {
	local index="$1" image="$2"
	local sys="/sys/class/ubi" dev vol name free leb count size need

	dev="$sys/ubi0"
	if [ ! -e "$dev/mtd_num" ]; then
		# RAM boot may leave NAND unattached. Do not attach during -T.
		[ -z "$(nand_find_ubi rootfs)" ]
		return $?
	fi
	[ "$(cat "$dev/mtd_num")" = "$index" ] || return 1
	free="$(cat "$dev/avail_eraseblocks")" || return 1
	leb="$(cat "$dev/eraseblock_size")" || return 1
	case "$free:$leb" in *[!0-9:]*|:*|*:) return 1 ;; esac
	[ "$leb" -gt 0 ] || return 1

	for vol in "$sys"/ubi0_*; do
		[ -e "$vol/name" ] || continue
		name="$(cat "$vol/name")" || return 1
		case "$name" in
		kernel|rootfs|rootfs_data|wifi_fw|ubi_rootfs)
			count="$(cat "$vol/reserved_ebs")" || return 1
			case "$count" in ''|*[!0-9]*) return 1 ;; esac
			free=$((free + count))
			;;
		*)
			# The bootloader and kernel need IDs 0 and 1.
			case "${vol##*/}" in ubi0_0|ubi0_1) return 1 ;; esac
			;;
		esac
	done

	# The tar bounds both payloads. Allow an extra LEB for separate
	# kernel/root rounding, two for provisioning, and 4 MiB for overlay.
	size="$(wc -c < "$image")" || return 1
	need=$(((size + leb - 1) / leb + 1 + (131072 + leb - 1) / leb + (4194304 + leb - 1) / leb))
	[ "$free" -ge "$need" ]
}

dr5424s_validated_root_mtd() {
	local index

	index="$(dr5424s_root_mtd)" || {
		echo "DR5424S: unexpected NAND layout or alternate boot slot." >&2
		return 74
	}
	dr5424s_check_archive "$1" >&2 || {
		echo "DR5424S: expected a FIT/SquashFS sysupgrade archive for this board." >&2
		return 74
	}
	dr5424s_check_ubi "$index" "$1" || {
		echo "DR5424S: primary UBI layout or available space unsuitable." >&2
		return 74
	}
	echo "$index"
}

dr5424s_prepare_ubi() {
	local index="$1" image="$2"
	local ubi name vol

	ubi="$(nand_find_ubi "$CI_UBIPART")"
	if [ -z "$ubi" ]; then
		[ ! -e /sys/class/ubi/ubi0/mtd_num ] || return 1
		ubiattach -m "$index" -d 0 -O 2048 || return 1
		ubi="$(nand_find_ubi "$CI_UBIPART")"
	fi
	[ "$ubi" = ubi0 ] || return 1
	dr5424s_check_ubi "$index" "$image" || return 1

	for name in wifi_fw ubi_rootfs; do
		vol="$(nand_find_volume "$ubi" "$name")"
		[ -n "$vol" ] || continue
		nand_remove_ubiblock "$vol" || return 1
		ubirmvol "/dev/$ubi" -N "$name" || return 1
	done
}

dr5424s_do_upgrade() {
	local index

	index="$(dr5424s_validated_root_mtd "$1")" || return 1
	CI_UBIPART="rootfs"
	CI_KERNPART="kernel"
	CI_ROOTPART="rootfs"
	CI_SKIP_KERNEL_MTD=1

	dr5424s_prepare_ubi "$index" "$1" || {
		echo "DR5424S: cannot prepare UBI on the primary NAND partition." >&2
		return 1
	}
	nand_do_upgrade "$1"
}
