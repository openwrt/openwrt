# SPDX-License-Identifier: GPL-2.0-or-later

PART_NAME=firmware
REQUIRE_IMAGE_METADATA=1

d2200d_check_image() {
	local image="$1"
	local size
	local swid
	local imagelen
	local apptype
	local mainlen_hex
	local mainlen
	local rootfs_hdr_off
	local rootfs_payload_off
	local rootfs_type_hex
	local magic_hex
	local used_le
	local used_hex
	local squashfs_used
	local rootfs_data_off
	local marker_hex

	[ -f "$image" ] || return 1
	size="$(wc -c < "$image" 2>/dev/null)" || return 1
	[ "$size" -ge $((0x174)) ] || return 1

	swid="$(dd if="$image" bs=1 skip=36 count=13 2>/dev/null)"
	[ "$swid" = "D2200D-10000S" ] || return 1

	imagelen="$(dd if="$image" bs=1 skip=196 count=4 2>/dev/null | hexdump -v -e '1/1 "%02x"')"
	[ "$imagelen" = "00cffffc" ] || return 1

	apptype="$(dd if="$image" bs=1 skip=212 count=9 2>/dev/null)"
	[ "$apptype" = "A_MainApp" ] || return 1

	# The sysupgrade image carries the container through the rootfs_data
	# erase block start plus the deadc0de marker (plus fwtool metadata).
	# Derive the rootfs location from the A_MainApp slot length and validate
	# its header, squashfs size and marker.
	mainlen_hex="$(hexdump -s $((0xd0 + 0x98)) -n 4 -v -e '1/1 "%02x"' "$image" 2>/dev/null)"
	[ "${#mainlen_hex}" -eq 8 ] || return 1
	mainlen=$((0x$mainlen_hex))
	rootfs_hdr_off=$((0x174 + mainlen))
	rootfs_payload_off=$((rootfs_hdr_off + 0xa4))
	[ "$rootfs_hdr_off" -gt $((0x174)) ] || return 1
	[ "$rootfs_payload_off" -lt $((0xcffffc)) ] || return 1
	[ "$size" -ge $((rootfs_payload_off + 48)) ] || return 1

	rootfs_type_hex="$(hexdump -s $((rootfs_hdr_off + 4)) -n 8 -v -e '1/1 "%02x"' "$image" 2>/dev/null)"
	[ "$rootfs_type_hex" = "415f524f4f544653" ] || return 1

	magic_hex="$(hexdump -s "$rootfs_payload_off" -n 4 -v -e '1/1 "%02x"' "$image" 2>/dev/null)"
	[ "$magic_hex" = "68737173" ] || return 1

	# squashfs superblock bytes_used is a little-endian u64 at +40; the
	# image is far below 4 GiB, so checking the low 32 bits is enough.
	used_le="$(hexdump -s $((rootfs_payload_off + 40)) -n 4 -v -e '1/1 "%02x"' "$image" 2>/dev/null)"
	[ "${#used_le}" -eq 8 ] || return 1
	used_hex="$(echo "$used_le" | sed 's/^\(..\)\(..\)\(..\)\(..\)$/\4\3\2\1/')"
	squashfs_used=$((0x$used_hex))
	[ "$squashfs_used" -gt 0 ] || return 1
	[ $((rootfs_payload_off % 0x10000)) -eq 0 ] || return 1
	rootfs_data_off=$((rootfs_payload_off + \
		((squashfs_used + 0xffff) / 0x10000) * 0x10000))
	[ "$rootfs_data_off" -lt $((0xcf0000)) ] || return 1
	[ "$size" -ge $((rootfs_data_off + 4)) ] || return 1
	marker_hex="$(hexdump -s "$rootfs_data_off" -n 4 -v -e '1/1 "%02x"' "$image" 2>/dev/null)"
	[ "$marker_hex" = "deadc0de" ] || return 1

	return 0
}

platform_check_image() {
	case "$(board_name)" in
	netgear,d2200d)
		d2200d_check_image "$1"
		;;
	*)
		return 0
		;;
	esac
}

platform_do_upgrade() {
	local vector_block="/tmp/d2200d-vector.bin"

	case "$(board_name)" in
	netgear,d2200d)
		# sysupgrade.bin carries the container through the rootfs_data
		# erase block start plus the deadc0de marker.  mtd -j uses the
		# marker to splice sysupgrade.tgz into a fresh JFFS2 rootfs_data.
		# The Netgear bootloader reads the 32-bit update vector from the
		# last 4 bytes of flash (0xfffffc), validates it as an application
		# address inside flash, and refuses to boot if it is missing or
		# invalid.  The compact payload does not include the reserved
		# final 64 KiB erase block, so restore that block with erased-NOR
		# 0xff padding and the stock vector 0xb8300000 at 0xcffffc.
		if [ -n "$UPGRADE_BACKUP" ]; then
			fwtool -q -T -i /dev/null "$1" | \
				mtd $MTD_ARGS -j "$UPGRADE_BACKUP" write - firmware || return 1
		else
			fwtool -q -T -i /dev/null "$1" | \
				mtd $MTD_ARGS write - firmware || return 1
		fi

		# head/tr are not copied into the sysupgrade ramfs; use awk to
		# generate the 65532 erased-NOR bytes before the vector.
		{
			awk 'BEGIN { for (i = 0; i < 65532; i++) printf "%c", 255 }'
			printf '\270\060\000\000'
		} > "$vector_block" || return 1
		[ "$(wc -c < "$vector_block")" -eq $((0x10000)) ] || return 1
		mtd $MTD_ARGS -p $((0xcf0000)) write "$vector_block" firmware || return 1
		rm -f "$vector_block"
		;;
	*)
		default_do_upgrade "$1"
		;;
	esac
}
