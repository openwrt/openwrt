# SPDX-License-Identifier: GPL-2.0-only

PART_NAME=firmware
REQUIRE_IMAGE_METADATA=1

platform_check_image() {
	local mtd

	[ "$(board_name)" = "renesas,smarc-rzg2l" ] || return 1
	[ "$(get_magic_long "$1")" = "d00dfeed" ] || return 74
	mtd="$(find_mtd_index "$PART_NAME")"
	[ -n "$mtd" ] || return 74
	[ "$(cat "/sys/class/mtd/mtd$mtd/size")" = "16777216" ] || return 74
	[ "$(wc -c < "$1")" -le 16777216 ] || return 74
}
