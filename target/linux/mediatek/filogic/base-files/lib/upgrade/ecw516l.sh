# SPDX-License-Identifier: GPL-2.0-only

ecw516l_mtdparts() {
	local first second

	case "$1" in
		0) first=ubi; second=ubi_1 ;;
		1) first=ubi_1; second=ubi ;;
		*) return 1 ;;
	esac

	printf 'nmbm0:1024k(bl2),512k(u-boot-env),4096k(factory),2048k(fip),111616k(%s),111616k(%s),384k(cert),640k(userconfig),384k(crashdump)\n' \
		"$first" "$second"
}

ecw516l_slot() {
	local live next env from to parts state slot

	live="$(find_mtd_index ubi)"
	next="$(find_mtd_index ubi_1)"
	env="$(find_mtd_index u-boot-env)"
	[ -n "$live" ] && [ -n "$next" ] && [ -n "$env" ] || return 1

	[ "$(cat "/sys/class/mtd/mtd$env/offset")" = "$((0x100000))" ] &&
		[ "$(cat "/sys/class/mtd/mtd$env/size")" = "$((0x80000))" ] || return 1
	[ "$(cat "/sys/class/mtd/mtd$live/size")" = "$((0x6d00000))" ] &&
		[ "$(cat "/sys/class/mtd/mtd$next/size")" = "$((0x6d00000))" ] || return 1

	from="$(cat "/sys/class/mtd/mtd$live/offset")"
	to="$(cat "/sys/class/mtd/mtd$next/offset")"
	case "$from:$to" in
		"$((0x780000)):$((0x7480000))") slot=0 ;;
		"$((0x7480000)):$((0x780000))") slot=1 ;;
		*) return 1 ;;
	esac

	parts="$(ecw516l_mtdparts "$slot")" || return 1
	state="$(fw_printenv active_fw mtdparts 2>&1)" || return 1
	[ "$state" = "$(printf 'active_fw=%s\nmtdparts=%s' "$slot" "$parts")" ] || return 1
	printf '%s\n' "$slot"
}

ecw516l_check_image() {
	local data root_dev root_vol

	ecw516l_slot >/dev/null || {
		echo "ECW516L: running and saved slot mappings disagree"
		return 1
	}

	data="$(nand_find_ubi ubi)" || return 1
	[ -n "$data" ] || return 1
	root_vol="$(nand_find_volume "$data" rootfs)"
	[ -n "$root_vol" ] || return 1
	root_dev="$(cat "/sys/class/block/ubiblock${root_vol#ubi}/dev")" || return 1
	awk -v dev="$root_dev" '
		$3 == dev && $5 == "/rom" {
			for (i = 7; i < NF; i++)
				if ($i == "-" && $(i + 1) == "squashfs")
					found = 1
		}
		END { exit !found }
	' /proc/self/mountinfo || return 1

	tar xOf "$1" sysupgrade-engenius_ecw516l/CONTROL >/dev/null 2>&1 &&
		nand_do_platform_check engenius,ecw516l "$1"
}

ecw516l_write_volume() {
	local file="$1" volume="$2" length expected actual

	length="$(wc -c < "$file")" || return 1
	ubiupdatevol "/dev/$volume" "$file" || return 1
	expected="$(sha256sum < "$file")" || return 1
	actual="$(head -c "$length" "/dev/$volume" | sha256sum)" || return 1
	[ "$actual" = "$expected" ]
}

ecw516l_stage_upgrade() {
	local image="$1" dir="$2" ubidev kernel_vol root_vol

	tar xOf "$image" sysupgrade-engenius_ecw516l/kernel > "$dir/kernel" &&
		tar xOf "$image" sysupgrade-engenius_ecw516l/root > "$dir/root" &&
		[ "$(identify "$dir/kernel" cat "")" = fit ] &&
		[ "$(identify "$dir/root" cat "")" = squashfs ] || return 1

	nand_upgrade_prepare_ubi "$(wc -c < "$dir/root")" squashfs \
		"$(wc -c < "$dir/kernel")" || return 1
	ubidev="$(nand_find_ubi "$CI_UBIPART")" || return 1
	[ -n "$ubidev" ] || return 1
	kernel_vol="$(nand_find_volume "$ubidev" kernel)" || return 1
	root_vol="$(nand_find_volume "$ubidev" rootfs)" || return 1
	[ -n "$kernel_vol" ] && [ -n "$root_vol" ] || return 1

	ecw516l_write_volume "$dir/root" "$root_vol" &&
		ecw516l_write_volume "$dir/kernel" "$kernel_vol" &&
		nand_do_restore_config && sync
}

ecw516l_do_upgrade() {
	local image="$1" slot target parts dir state result=0

	slot="$(ecw516l_slot)" || return 1
	target="$((1-slot))"
	parts="$(ecw516l_mtdparts "$target")" || return 1
	dir="$(mktemp -d /tmp/ecw516l-upgrade.XXXXXX)" || return 1

	CI_UBIPART=ubi_1
	ecw516l_stage_upgrade "$image" "$dir" || result=$?
	rm -rf "$dir" || return 1
	[ "$result" -eq 0 ] || return "$result"

	if ! printf 'active_fw %s\nmtdparts %s\n' "$target" "$parts" | fw_setenv -s - ||
		! state="$(fw_printenv active_fw mtdparts 2>&1)" ||
		[ "$state" != "$(printf 'active_fw=%s\nmtdparts=%s' "$target" "$parts")" ]; then
		echo "ECW516L: saved slot state uncertain; check U-Boot before rebooting" >&2
		exit 1
	fi
}
