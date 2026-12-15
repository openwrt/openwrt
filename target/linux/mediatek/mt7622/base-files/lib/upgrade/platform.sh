REQUIRE_IMAGE_METADATA=1
RAMFS_COPY_BIN='fitblk fit_check_sign fw_printenv fw_setenv cmp head'
RAMFS_COPY_DATA='/etc/fw_env.config'

M32_KERNEL_SLOT_SIZE=8388608

m32_preflight() {
	local b missing=""
	for b in mtd ubiupdatevol ubiattach ubidetach fw_printenv fw_setenv \
		dd tar hexdump cmp wc grep head; do
		command -v "$b" >/dev/null 2>&1 || missing="$missing $b"
	done
	if [ -n "$missing" ]; then
		echo "m32: preflight failed, missing tools:$missing"
		return 1
	fi
	return 0
}

m32_boot_slot() {
	local slot
	slot="$(sed -n 's/.*boot_part=Kernel\([12]\).*/\1/p' /proc/cmdline)"
	[ -n "$slot" ] || return 1
	echo "$slot"
}

# Pin the vendor env to the slot that booted. boot_part selects
# ub1/ub2 in the vendor U-Boot; sw_active/sw_tryactive are written
# with the same values the vendor firmware itself keeps for that
# slot (measured on stock: boot_part=1, sw_active=1,
# sw_tryactive=2), so a drifted env cannot steer the next boot
# to the other slot.
m32_env_commit() {
	local slot="$1" other=$((3 - $1))
	local cur_boot_part cur_sw_active cur_sw_tryactive
	cur_boot_part="$(fw_printenv -n boot_part 2>/dev/null)"
	cur_sw_active="$(fw_printenv -n sw_active 2>/dev/null)"
	cur_sw_tryactive="$(fw_printenv -n sw_tryactive 2>/dev/null)"
	[ "$cur_boot_part" = "$slot" ] && [ "$cur_sw_active" = "$slot" ] && \
		[ "$cur_sw_tryactive" = "$other" ] && return 0
	printf 'boot_part %s\nsw_active %s\nsw_tryactive %s\n' \
		"$slot" "$slot" "$other" | fw_setenv -s -
}

m32_flash_tar() {
	local tar_file="$1"
	local cmd="${2:-cat}"
	local board_dir kernel_length rootfs_length rootfs_type
	local slot parent parent_mtd ubidev root_ubivol kmagic rmagic klen2
	local bad_blocks blk

	m32_preflight || return 1

	board_dir="$($cmd < "$tar_file" | tar tf - | grep -m 1 '^sysupgrade-.*/$')"
	board_dir="${board_dir%/}"
	[ -n "$board_dir" ] || { echo "m32: no sysupgrade dir in tar"; return 1; }

	kernel_length=$( ($cmd < "$tar_file" | tar xOf - "$board_dir/kernel" | wc -c) 2>/dev/null )
	rootfs_length=$( ($cmd < "$tar_file" | tar xOf - "$board_dir/root" | wc -c) 2>/dev/null )
	[ -n "$kernel_length" ] && [ "$kernel_length" != 0 ] || { echo "m32: empty kernel"; return 1; }
	[ -n "$rootfs_length" ] && [ "$rootfs_length" != 0 ] || { echo "m32: empty rootfs"; return 1; }

	if [ "$kernel_length" -gt "$M32_KERNEL_SLOT_SIZE" ]; then
		echo "m32: kernel FIT $kernel_length exceeds 8 MiB slot; aborting before erase"
		return 1
	fi

	kmagic="$(get_magic_long_tar "$tar_file" "$cmd" "$board_dir/kernel")"
	[ "$kmagic" = "d00dfeed" ] || { echo "m32: kernel is not a FIT ($kmagic)"; return 1; }

	slot="$(m32_boot_slot)" || {
		echo "m32: cannot tell which slot booted; aborting"; return 1; }
	parent="Kernel$slot"
	parent_mtd="$(find_mtd_index "$parent")"
	[ -n "$parent_mtd" ] || { echo "m32: $parent partition not found"; return 1; }

	rootfs_type="$(identify_tar "$tar_file" "$cmd" "$board_dir/root")"

	$cmd < "$tar_file" | tar xOf - "$board_dir/kernel" > /tmp/m32-kernel.fit || {
		echo "m32: kernel extract failed"; return 1; }
	klen2=$(wc -c < /tmp/m32-kernel.fit)
	[ "$klen2" = "$kernel_length" ] || { echo "m32: kernel extract size mismatch"; return 1; }

	m32_env_commit "$slot" || {
		echo "m32: env commit failed; aborting before erase"; return 1; }

	dd if=/dev/zero bs=4096 count=1 2>/dev/null | mtd write - "$CI_KERNPART" || {
		echo "m32: kernel invalidate failed"; return 1; }

	nand_upgrade_prepare_ubi "$rootfs_length" "$rootfs_type" "" "0" || {
		echo "m32: UBI prepare failed"; return 1; }

	ubidev="$(nand_find_ubi "${CI_ROOT_UBIPART:-$CI_UBIPART}")"
	root_ubivol="$(nand_find_volume "$ubidev" "$CI_ROOTPART")"
	[ -n "$root_ubivol" ] || { echo "m32: rootfs volume not found"; return 1; }

	$cmd < "$tar_file" | tar xOf - "$board_dir/root" | \
		ubiupdatevol "/dev/$root_ubivol" -s "$rootfs_length" - || {
		echo "m32: rootfs write failed"; return 1; }

	mtd write /tmp/m32-kernel.fit "$parent" || {
		echo "m32: kernel mtd write failed"; return 1; }

	# Read the kernel back and compare it byte for byte. Trim
	# the read-back to the kernel length with head -c and use
	# plain cmp: stage2 runs the running system's cmp, and
	# older BusyBox cmp has no -n option. mtd write skips bad
	# blocks but a plain read does not, so with bad blocks in
	# the partition a byte compare can fail on a good write.
	# Only then, fall back to checking the FIT magic on the
	# first readable block; mtd write has already reported
	# any real write error above.
	if dd if="/dev/mtd${parent_mtd}" of=/tmp/m32-kernel.read bs=131072 count=64 2>/dev/null && \
		head -c "$kernel_length" /tmp/m32-kernel.read > /tmp/m32-kernel.trim && \
		cmp /tmp/m32-kernel.fit /tmp/m32-kernel.trim; then
		rmagic="$(dd if="/dev/mtd${parent_mtd}" bs=4 count=1 2>/dev/null | hexdump -v -n 4 -e '1/1 "%02x"')"
		[ "$rmagic" = "d00dfeed" ] || { echo "m32: kernel magic verify failed ($rmagic)"; return 1; }
	else
		bad_blocks="$(cat "/sys/class/mtd/mtd${parent_mtd}/bad_blocks" 2>/dev/null)"
		if [ "${bad_blocks:-0}" = "0" ]; then
			echo "m32: kernel read-back mismatch"
			return 1
		fi
		echo "m32: $bad_blocks bad block(s) in $parent; skipping byte verify"
		rmagic=""
		blk=0
		while [ "$blk" -lt 64 ]; do
			if dd if="/dev/mtd${parent_mtd}" of=/tmp/m32-kernel.blk bs=131072 skip="$blk" count=1 2>/dev/null; then
				rmagic="$(hexdump -v -n 4 -e '1/1 "%02x"' /tmp/m32-kernel.blk)"
				break
			fi
			blk=$((blk + 1))
		done
		[ "$rmagic" = "d00dfeed" ] || { echo "m32: kernel magic verify failed ($rmagic)"; return 1; }
	fi

	return 0
}

m32_do_upgrade() {
	local file="$1"
	local cmd="$(identify_if_gzip "$file")cat"
	sync
	if nand_verify_tar_file "$file" "$cmd" && m32_flash_tar "$file" "$cmd"; then
		nand_do_upgrade_success
	else
		nand_do_upgrade_failed
	fi
}

platform_do_upgrade() {
	local board=$(board_name)

	case "$board" in
	bananapi,bpi-r64|\
	linksys,e8450-ubi|\
	ubnt,unifi-6-lr-v1-ubootmod|\
	ubnt,unifi-6-lr-v2-ubootmod|\
	ubnt,unifi-6-lr-v3-ubootmod|\
	xiaomi,redmi-router-ax6s)
		fit_do_upgrade "$1"
		;;
	buffalo,wsr-2533dhp2|\
	buffalo,wsr-2533dhp3|\
	buffalo,wsr-3200ax4s)
		buffalo_do_upgrade "$1"
		;;
	dlink,eagle-pro-ai-m32-a1|\
	dlink,eagle-pro-ai-r32-a1)
		m32_do_upgrade "$1"
		;;
	elecom,wrc-g01|\
	elecom,wrc-x3200gst3|\
	mediatek,mt7622-rfb1-ubi|\
	netgear,wax206|\
	totolink,a8000ru)
		nand_do_upgrade "$1"
		;;
	linksys,e8450)
		if grep -q mtdparts=slave /proc/cmdline; then
			PART_NAME=firmware2
		else
			PART_NAME=firmware1
		fi
		default_do_upgrade "$1"
		;;
	smartrg,sdg-841-t6)
		CI_KERNPART="boot"
		CI_ROOTPART="res1"
		emmc_do_upgrade "$1"
		;;
	*)
		default_do_upgrade "$1"
		;;
	esac
}

PART_NAME=firmware

platform_check_image() {
	local board=$(board_name)
	local magic="$(get_magic_long "$1")"

	[ "$#" -gt 1 ] && return 1

	case "$board" in
	buffalo,wsr-2533dhp2|\
	buffalo,wsr-2533dhp3|\
	buffalo,wsr-3200ax4s)
		buffalo_check_image "$board" "$magic" "$1" || return 1
		;;
	dlink,eagle-pro-ai-m32-a1|\
	dlink,eagle-pro-ai-r32-a1)
		nand_do_platform_check "$board" "$1" || return $?
		local b missing=""
		for b in mtd ubiupdatevol fw_printenv fw_setenv cmp hexdump head; do
			command -v "$b" >/dev/null 2>&1 || missing="$missing $b"
		done
		if [ -n "$missing" ]; then
			echo "m32: missing tools on running system:$missing; refusing upgrade"
			return 1
		fi
		m32_boot_slot >/dev/null || {
			echo "m32: cannot tell which slot booted; refusing upgrade"
			return 1
		}
		local cmd="$(identify_if_gzip "$1")cat"
		local board_dir="$($cmd < "$1" | tar tf - | grep -m 1 '^sysupgrade-.*/$')"
		board_dir="${board_dir%/}"
		[ -n "$board_dir" ] || {
			echo "m32: only sysupgrade tar images are supported"
			return 1
		}
		local klen=$( ($cmd < "$1" | tar xOf - "$board_dir/kernel" | wc -c) 2>/dev/null )
		[ -n "$klen" ] && [ "$klen" != "0" ] || {
			echo "m32: no kernel in sysupgrade tar"
			return 1
		}
		if [ "$klen" -gt "$M32_KERNEL_SLOT_SIZE" ]; then
			echo "m32: kernel FIT $klen exceeds 8 MiB slot; use recovery image"
			return 1
		fi
		return 0
		;;
	elecom,wrc-g01|\
	elecom,wrc-x3200gst3|\
	mediatek,mt7622-rfb1-ubi|\
	netgear,wax206|\
	smartrg,sdg-841-t6|\
	totolink,a8000ru)
		nand_do_platform_check "$board" "$1"
		return $?
		;;
	*)
		fit_check_image "$1"
		return $?
		;;
	esac

	return 0
}

platform_copy_config() {
	case "$(board_name)" in
	bananapi,bpi-r64)
		if [ "$CI_METHOD" = "emmc" ]; then
			emmc_copy_config
		fi
		;;
	smartrg,sdg-841-t6)
		emmc_copy_config
		;;
	esac
}
