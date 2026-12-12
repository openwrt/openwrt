#!/bin/sh

REQUIRE_IMAGE_METADATA=1

platform_check_image() {
	case "$(board_name)" in
	wallys,dr5424s)
		dr5424s_validated_root_mtd "$1" >/dev/null
		;;
	*)
		return 74
		;;
	esac
}

platform_do_upgrade() {
	case "$(board_name)" in
	wallys,dr5424s)
		dr5424s_do_upgrade "$1"
		;;
	*)
		return 1
		;;
	esac
}
