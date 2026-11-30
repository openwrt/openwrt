REQUIRE_IMAGE_METADATA=1
RAMFS_COPY_BIN='fitblk fit_check_sign yafut'

platform_do_upgrade() {
  local board=$(board_name)

  case "$board" in
  askey,rtf8225vw |\
  genexis,arcee |\
  genexis,e650 |\
  genexis,laxy |\
  genexis,pixly_r1 |\
  genexis,rodimus_r1 |\
  genexis,zephyr)
    fit_do_upgrade "$1"
    ;;
  *)
    nand_do_upgrade "$1"
    ;;
  esac
  sync
}

platform_check_image() {
  local board=$(board_name)
  [ "$#" -gt 1 ] && return 1

  case "$board" in
  askey,rtf8225vw |\
  genexis,arcee |\
  genexis,e650 |\
  genexis,laxy |\
  genexis,pixly_r1 |\
  genexis,rodimus_r1 |\
  genexis,zephyr)
    fit_check_image "$1"
    return $?
    ;;
  esac

  return 0
}
