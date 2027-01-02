PART_NAME=firmware
REQUIRE_IMAGE_METADATA=1

RAMFS_COPY_BIN='fw_printenv fw_setenv head seq'
RAMFS_COPY_DATA='/etc/fw_env.config /var/lock/fw_printenv.lock'

xiaomi_initramfs_prepare() {
	# Wipe UBI if running initramfs
	[ "$(rootfs_type)" = "tmpfs" ] || return 0

	local rootfs_mtdnum="$( find_mtd_index rootfs )"
	if [ ! "$rootfs_mtdnum" ]; then
		echo "unable to find mtd partition rootfs"
		return 1
	fi

	local kern_mtdnum="$( find_mtd_index ubi_kernel )"
	if [ ! "$kern_mtdnum" ]; then
		echo "unable to find mtd partition ubi_kernel"
		return 1
	fi

	ubidetach -m "$rootfs_mtdnum"
	ubiformat /dev/mtd$rootfs_mtdnum -y

	ubidetach -m "$kern_mtdnum"
	ubiformat /dev/mtd$kern_mtdnum -y
}

asus_initial_setup() {
	# Remove existing linux and jffs2 volumes
	[ "$(rootfs_type)" = "tmpfs" ] || return 0

	ubirmvol /dev/ubi0 -N linux
	ubirmvol /dev/ubi0 -N jffs2
}

remove_oem_ubi_volume() {
	local oem_volume_name="$1"
	local oem_ubivol
	local mtdnum
	local ubidev

	mtdnum=$(find_mtd_index "$CI_UBIPART")
	if [ ! "$mtdnum" ]; then
		return
	fi

	ubidev=$(nand_find_ubi "$CI_UBIPART")
	if [ ! "$ubidev" ]; then
		ubiattach --mtdn="$mtdnum"
		ubidev=$(nand_find_ubi "$CI_UBIPART")
	fi

	if [ "$ubidev" ]; then
		oem_ubivol=$(nand_find_volume "$ubidev" "$oem_volume_name")
		[ "$oem_ubivol" ] && ubirmvol "/dev/$ubidev" --name="$oem_volume_name"
	fi
}

tplink_get_boot_part() {
	local cur_boot_part
	local args

	# Try to find rootfs from kernel arguments
	read -r args < /proc/cmdline
	for arg in $args; do
		local ubi_mtd_arg=${arg#ubi.mtd=}
		case "$ubi_mtd_arg" in
		rootfs|rootfs_1)
			echo "$ubi_mtd_arg"
			return
		;;
		esac
	done

	# Fallback to u-boot env (e.g. when running initramfs)
	cur_boot_part="$(/usr/sbin/fw_printenv -n tp_boot_idx)"
	case $cur_boot_part in
	1)
		echo rootfs_1
		;;
	0|*)
		echo rootfs
		;;
	esac
}

tplink_do_upgrade() {
	local new_boot_part

	case $(tplink_get_boot_part) in
	rootfs)
		CI_UBIPART="rootfs_1"
		new_boot_part=1
	;;
	rootfs_1)
		CI_UBIPART="rootfs"
		new_boot_part=0
	;;
	esac

	fw_setenv -s - <<-EOF
		tp_boot_idx $new_boot_part
	EOF

	remove_oem_ubi_volume ubi_rootfs
	nand_do_upgrade "$1"
}

linksys_mx_pre_upgrade() {
	local setenv_script="/tmp/fw_env_upgrade"

	CI_UBIPART="rootfs"
	boot_part="$(fw_printenv -n boot_part)"
	if [ -n "$UPGRADE_OPT_USE_CURR_PART" ]; then
		if [ "$boot_part" -eq "2" ]; then
			CI_KERNPART="alt_kernel"
			CI_UBIPART="alt_rootfs"
		fi
	else
		if [ "$boot_part" -eq "1" ]; then
			echo "boot_part 2" >> $setenv_script
			CI_KERNPART="alt_kernel"
			CI_UBIPART="alt_rootfs"
		else
			echo "boot_part 1" >> $setenv_script
		fi
	fi

	boot_part_ready="$(fw_printenv -n boot_part_ready)"
	if [ "$boot_part_ready" -ne "3" ]; then
		echo "boot_part_ready 3" >> $setenv_script
	fi

	auto_recovery="$(fw_printenv -n auto_recovery)"
	if [ "$auto_recovery" != "yes" ]; then
		echo "auto_recovery yes" >> $setenv_script
	fi

	if [ -f "$setenv_script" ]; then
		fw_setenv -s $setenv_script || {
			echo "failed to update U-Boot environment"
			return 1
		}
	fi
}

# Datto AP840: NOR with the U-Boot "datchk" patchset. The SoC has two image
# regions (slot 1: 0:HLOS + rootfs, slot 2: bakhlos + bakroot), but U-Boot
# only passes "boot_select" to Linux, not a rootfs selector, and OpenWrt's
# "rootfs" mtd label is static (slot 1). So OpenWrt lives in slot 1 only:
# sysupgrade writes slot 1 in place from the stage2 ramfs and updates the
# datchk checksums + bootseq. Slot 2 remains the vendor image as a fallback.
datto_ap840_do_upgrade() {
	local tar_file="$1"
	local setenv_script="/tmp/fw_env_upgrade"
	local next_boot_part=1
	local kernel_part="0:HLOS"
	local rootfs_part="rootfs"
	local bootseq="1,2"

	local kernel_mtd="$(find_mtd_index "$kernel_part")"
	local kernel_offset="$(cat /sys/class/mtd/mtd${kernel_mtd}/offset)"
	local kernel_erasesize="$(cat /sys/class/mtd/mtd${kernel_mtd}/erasesize)"
	local total_size="$(cat /sys/class/mtd/mtd${kernel_mtd}/size)"

	local rootfs_mtd="$(find_mtd_index "$rootfs_part")"
	local rootfs_offset="$(cat /sys/class/mtd/mtd${rootfs_mtd}/offset)"
	local rootfs_size="$(cat /sys/class/mtd/mtd${rootfs_mtd}/size)"

	local board_dir="$(tar tf "$tar_file" | grep -m 1 '^sysupgrade-.*/$')"
	board_dir="${board_dir%/}"

	local kernel_length="$(tar xf "$tar_file" "${board_dir}/kernel" -O | wc -c)"
	local kernel_length_padded=$(((kernel_length + kernel_erasesize - 1) / kernel_erasesize))
	kernel_length_padded=$((kernel_length_padded * kernel_erasesize))
	local rootfs_length="$(tar xf "$tar_file" "${board_dir}/root" -O | wc -c)"
	# size/checksum of the rootfs exclude the 4-byte appended EOF marker
	rootfs_length=$((rootfs_length - 4))

	# Refuse an image that would overflow its partition before erasing
	# anything, so an oversized payload cannot brick the device.
	if [ "$kernel_length_padded" -gt "$total_size" ]; then
		echo "kernel too big for the 0:HLOS partition"
		return 1
	fi
	if [ "$((rootfs_length + 4))" -gt "$rootfs_size" ]; then
		echo "rootfs too big for the rootfs partition"
		return 1
	fi

	local kernel_md5="$(tar xf "$tar_file" "${board_dir}/kernel" -O | md5sum)"
	kernel_md5="${kernel_md5%% *}"
	local rootfs_md5="$(tar xf "$tar_file" "${board_dir}/root" -O | \
		dd bs=1 count="$rootfs_length" 2>/dev/null | md5sum)"
	rootfs_md5="${rootfs_md5%% *}"

	local restore_backup
	[ -n "$UPGRADE_BACKUP" ] && restore_backup="${MTD_CONFIG_ARGS} -j ${UPGRADE_BACKUP}"

	# Write by mtd device node, not label: the "mtd" tool mis-parses the
	# "0:" prefix in labels like "0:HLOS" and silently fails to open it.
	# Stop on any erase/write failure before touching the next partition or
	# the boot environment, so the bootloader never gets checksums for bytes
	# that were not fully written.
	mtd -q erase "/dev/mtd${kernel_mtd}" || return 1
	tar xf "$tar_file" "${board_dir}/kernel" -O | \
		mtd write - "/dev/mtd${kernel_mtd}" || return 1

	mtd -q erase "/dev/mtd${rootfs_mtd}" || return 1
	tar xf "$tar_file" "${board_dir}/root" -O | \
		mtd $restore_backup write - "/dev/mtd${rootfs_mtd}" || return 1

	local rootfs_part_length=$((total_size - kernel_length_padded))

	{
		printf "bootseq %s\n" "$bootseq"
		printf "kernel_size_%i 0x%08x\n" "$next_boot_part" "$kernel_length_padded"
		printf "vmlinux_start_addr 0x%08x\n" "$kernel_offset"
		printf "vmlinux_size 0x%08x\n" "$kernel_length"
		printf "vmlinux_checksum %s\n" "$kernel_md5"
		printf "rootfs_size_%i 0x%08x\n" "$next_boot_part" "$rootfs_part_length"
		printf "rootfs_start_addr 0x%08x\n" "$rootfs_offset"
		printf "rootfs_size 0x%08x\n" "$rootfs_length"
		printf "rootfs_checksum %s\n" "$rootfs_md5"
	} > "$setenv_script"

	mkdir -p /var/lock
	fw_setenv -s "$setenv_script" || {
		echo "failed to update U-Boot environment"
		return 1
	}
}

platform_check_image() {
	return 0;
}

platform_pre_upgrade() {
	case "$(board_name)" in
	asus,rt-ax89x-b1|\
	asus,rt-ax89x-b2)
		asus_initial_setup
		;;
	redmi,ax6|\
	xiaomi,ax3600|\
	xiaomi,ax9000)
		xiaomi_initramfs_prepare
		;;
	esac
}

platform_do_upgrade() {
	case "$(board_name)" in
	aliyun,ap8220)
		active="$(fw_printenv -n active)"
		if [ "$active" -eq "1" ]; then
			CI_UBIPART="rootfs1"
		else
			CI_UBIPART="rootfs2"
		fi
		nand_do_upgrade "$1"
		;;
	arcadyan,aw1000|\
	cmcc,rm2-6|\
	compex,wpq873|\
	dynalink,dl-wrx36|\
	edimax,cax1800|\
	netgear,rax120v2|\
	netgear,rbr750|\
	netgear,rbr850|\
	netgear,rbs750|\
	netgear,rbs850|\
	netgear,sxr80|\
	netgear,sxs80|\
	netgear,wax218|\
	netgear,wax620|\
	netgear,wax630|\
	zyxel,nwa110ax|\
	zyxel,nwa210ax)
		nand_do_upgrade "$1"
		;;
	asus,rt-ax89x-b1|\
	asus,rt-ax89x-b2)
		CI_UBIPART="UBI_DEV"
		CI_KERNPART="linux"
		CI_ROOTPART="jffs2"
		nand_do_upgrade "$1"
		;;
	buffalo,wxr-5950ax12)
		CI_KERN_UBIPART="rootfs"
		CI_ROOT_UBIPART="user_property"
		CI_DATA_UBIPART="user_property"
		buffalo_upgrade_prepare
		nand_do_flash_file "$1" || nand_do_upgrade_failed
		nand_do_restore_config || nand_do_upgrade_failed
		buffalo_upgrade_optvol
		;;
	datto,ap840)
		datto_ap840_do_upgrade "$1"
		;;
	edgecore,eap102)
		active="$(fw_printenv -n active)"
		if [ "$active" -eq "1" ]; then
			CI_UBIPART="rootfs2"
		else
			CI_UBIPART="rootfs1"
		fi
		# force altbootcmd which handles partition change in u-boot
		fw_setenv bootcount 3
		fw_setenv upgrade_available 1
		nand_do_upgrade "$1"
		;;
	linksys,homewrk)
		CI_UBIPART="rootfs"
		remove_oem_ubi_volume ubi_rootfs
		nand_do_upgrade "$1"
		;;
	linksys,mx4200v1|\
	linksys,mx4200v2|\
	linksys,mx4300)
		linksys_mx_pre_upgrade "$1"
		remove_oem_ubi_volume squashfs
		nand_do_upgrade "$1"
		;;
	linksys,mx5300|\
	linksys,mx8500)
		linksys_mx_pre_upgrade "$1"
		remove_oem_ubi_volume ubifs
		nand_do_upgrade "$1"
		;;
	prpl,haze|\
	qnap,301w)
		CI_KERNPART="0:HLOS"
		CI_ROOTPART="rootfs"
		emmc_do_upgrade "$1"
		;;
	redmi,ax6|\
	xiaomi,ax3600|\
	xiaomi,ax9000)
		# Make sure that UART is enabled
		fw_setenv boot_wait on
		fw_setenv uart_en 1

		# Enforce single partition.
		fw_setenv flag_boot_rootfs 0
		fw_setenv flag_last_success 0
		fw_setenv flag_boot_success 1
		fw_setenv flag_try_sys1_failed 8
		fw_setenv flag_try_sys2_failed 8

		# Kernel and rootfs are placed in 2 different UBI
		CI_KERN_UBIPART="ubi_kernel"
		CI_ROOT_UBIPART="rootfs"
		CI_DATA_UBIPART="rootfs"
		nand_do_upgrade "$1"
		;;
	spectrum,sax1v1k)
		CI_KERNPART="0:HLOS"
		CI_ROOTPART="rootfs"
		CI_DATAPART="rootfs_data"
		emmc_do_upgrade "$1"
		;;
	tcl,linkhub-hh500v)
		tcl_upgrade_prepare
		nand_do_upgrade "$1"
		;;
	tplink,deco-x80-5g|\
	tplink,eap620hd-v1|\
	tplink,eap660hd-v1)
		tplink_do_upgrade "$1"
		;;
	yuncore,ax880)
		active="$(fw_printenv -n active)"
		if [ "$active" -eq "1" ]; then
			CI_UBIPART="rootfs_1"
		else
			CI_UBIPART="rootfs"
		fi
		# force altbootcmd which handles partition change in u-boot
		fw_setenv bootcount 3
		fw_setenv upgrade_available 1
		nand_do_upgrade "$1"
		;;
	zbtlink,zbt-z800ax)
		local mtdnum="$(find_mtd_index 0:bootconfig)"
		local alt_mtdnum="$(find_mtd_index 0:bootconfig1)"
		part_num="$(hexdump -e '1/1 "%01x|"' -n 1 -s 168 -C /dev/mtd$mtdnum | cut -f 1 -d "|" | head -n1)"
		# vendor firmware may swap the rootfs partition location, u-boot append: ubi.mtd=rootfs
		# since we use fixed-partitions, need to force boot from the first rootfs partition
		if [ "$part_num" -eq "1" ]; then
			mtd erase /dev/mtd$mtdnum
			mtd erase /dev/mtd$alt_mtdnum
		fi
		nand_do_upgrade "$1"
		;;
	zte,mf269)
		CI_KERN_UBIPART="ubi_kernel"
		CI_ROOT_UBIPART="rootfs"
		CI_DATA_UBIPART="rootfs"
		nand_do_upgrade "$1"
		;;
	zyxel,nbg7815)
		local config_mtdnum="$(find_mtd_index 0:bootconfig)"
		[ -z "$config_mtdnum" ] && reboot
		part_num="$(hexdump -e '1/1 "%01x|"' -n 1 -s 168 -C /dev/mtd$config_mtdnum | cut -f 1 -d "|" | head -n1)"
		if [ "$part_num" -eq "0" ]; then
			CI_KERNPART="0:HLOS"
			CI_ROOTPART="rootfs"
		else
			CI_KERNPART="0:HLOS_1"
			CI_ROOTPART="rootfs_1"
		fi
		emmc_do_upgrade "$1"
		;;
	*)
		default_do_upgrade "$1"
		;;
	esac
}

platform_copy_config() {
	case "$(board_name)" in
	prpl,haze|\
	qnap,301w|\
	spectrum,sax1v1k|\
	zyxel,nbg7815)
		emmc_copy_config
		;;
	esac
}
