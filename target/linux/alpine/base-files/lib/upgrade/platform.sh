PART_NAME=firmware
REQUIRE_IMAGE_METADATA=1

RAMFS_COPY_BIN='fw_printenv fw_setenv'
RAMFS_COPY_DATA='/etc/fw_env.config /var/lock/fw_printenv.lock'

platform_check_image() {
	return 0
}

platform_do_upgrade_mikrotik_nand() {
	local fw_mtd=$(find_mtd_part kernel)
	fw_mtd="${fw_mtd/block/}"
	[ -n "$fw_mtd" ] || return

	local board_dir=$(tar tf "$1" | grep -m 1 '^sysupgrade-.*/$')
	board_dir=${board_dir%/}
	[ -n "$board_dir" ] || return

	local kernel_len=$(tar xf "$1" ${board_dir}/kernel -O | wc -c)
	[ -n "$kernel_len" ] || return

	local ubidev=$(nand_attach_ubi ubi)
	[ -n "$ubidev" ] || return
	if [ -n "$(nand_find_volume $ubidev RouterOS)" ]; then
		ubirmvol /dev/$ubidev -N RouterOS || return
	fi

	tar xf "$1" ${board_dir}/kernel -O | ubiformat "$fw_mtd" -y -S $kernel_len -f -

	CI_KERNPART="none"
	nand_do_upgrade "$1"
}

platform_do_upgrade() {
	local board=$(board_name)

	case "$board" in
	checkpoint,l-71|\
	checkpoint,l-71w|\
	checkpoint,l-72|\
	netgear,r9000)
		CI_UBIPART="ubi"
		CI_KERNPART="kernel"
		nand_do_upgrade "$1"
		;;
	mikrotik,rb1100ahx4|\
	mikrotik,rb4011igs-rm)
		platform_do_upgrade_mikrotik_nand "$1"
		;;
	*)
		default_do_upgrade "$1"
		;;
	esac
}
