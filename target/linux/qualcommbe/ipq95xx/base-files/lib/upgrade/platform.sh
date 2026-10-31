PART_NAME=firmware
REQUIRE_IMAGE_METADATA=1

RAMFS_COPY_BIN='fw_printenv fw_setenv head cmp sha256sum tr mktemp'
RAMFS_COPY_DATA='/etc/fw_env.config /var/lock/fw_printenv.lock'

jiorouter_initial_setup() {
	[ "$(rootfs_type)" = "tmpfs" ] || return 0

	for tool in ubiformat fw_setenv; do
		command -v "$tool" >/dev/null || { echo "missing $tool"; exit 1; }
	done

	local mtdnum="$(find_mtd_index 0:APPSBLENV)"
	local ubi_mtdnum="$(find_mtd_index ubi)"
	if [ ! "$mtdnum" ] || [ ! "$ubi_mtdnum" ]; then
		echo "missing 0:APPSBLENV or ubi mtd partition"
		exit 1
	fi

	nand_detach_ubi ubi || exit 1
	ubiformat "/dev/mtd$ubi_mtdnum" -y || exit 1

	echo "/dev/mtd$mtdnum 0x0 0x40000 0x20000" > /etc/fw_env.config

	fw_setenv -s - <<-'EOF' || exit 1
		mtdids nand0=nand0
		mtdparts mtdparts=nand0:0xe100000@0x1700000(ubi)
		bootcmd ubi part ubi; ubi read 0x44000000 kernel; bootm 0x44000000
		bootargs console=ttyMSM0,115200n8 ubi.mtd=ubi root=/dev/ubiblock0_1 rootfstype=squashfs
	EOF
}

platform_check_image() {
	case "$(board_name)" in
	jiorouter,ax6000-jidu6111|\
	jiorouter,ax6000-jidu6411|\
	jiorouter,ax6000-jidu6611|\
	jiorouter,ax6000-jidu6711|\
	jiorouter,ax6000-jidu6811|\
	jiorouter,ax6000-jidu6911)
		nand_do_platform_check "$(board_name)" "$1"
		return $?
		;;
	linksys,ln6001)
		ln6001_preflight "$1" || {
			echo "LN6001 A/B preflight failed" >&2
			return 1
		}
		return 0
		;;
	nokia,beacon-10)
		[ -n "$(find_mmc_part owrt_kernel mmcblk0)" ] &&
			[ -n "$(find_mmc_part owrt_rootfs mmcblk0)" ] || {
			echo "Beacon 10 OpenWrt partitions not found" >&2
			return 1
		}
		return 0
		;;
	*)
		return 0
		;;
	esac
}

platform_pre_upgrade() {
	case "$(board_name)" in
	jiorouter,ax6000-jidu6111|\
	jiorouter,ax6000-jidu6411|\
	jiorouter,ax6000-jidu6611|\
	jiorouter,ax6000-jidu6711|\
	jiorouter,ax6000-jidu6811|\
	jiorouter,ax6000-jidu6911)
		jiorouter_initial_setup
		;;
	esac
}

platform_do_upgrade() {
	case "$(board_name)" in
	8devices,kiwi-dvk)
		CI_KERNPART="0:HLOS"
		CI_ROOTPART="rootfs"
		emmc_do_upgrade "$1"
		;;
	askey,sbe1v1k)
		CI_KERNPART="0:HLOS"
		CI_ROOTPART="rootfs"
		CI_DATAPART="rootfs_data"
		emmc_do_upgrade "$1"
		;;
	jiorouter,ax6000-jidu6111|\
	jiorouter,ax6000-jidu6411|\
	jiorouter,ax6000-jidu6611|\
	jiorouter,ax6000-jidu6711|\
	jiorouter,ax6000-jidu6811|\
	jiorouter,ax6000-jidu6911)
		CI_UBIPART="ubi"
		nand_do_upgrade "$1"
		;;
	linksys,ln6001)
		ln6001_do_upgrade "$1" || return 1
		;;
	nokia,beacon-10)
		CI_ROOTDEV="mmcblk0"
		CI_KERNPART="owrt_kernel"
		CI_ROOTPART="owrt_rootfs"
		emmc_do_upgrade "$1"
		;;
	*)
		default_do_upgrade "$1"
		;;
	esac
}

platform_copy_config() {
	case "$(board_name)" in
	8devices,kiwi-dvk|\
	askey,sbe1v1k|\
	nokia,beacon-10)
		emmc_copy_config
		;;
	esac
}
