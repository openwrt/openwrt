PART_NAME=firmware
REQUIRE_IMAGE_METADATA=1

RAMFS_COPY_BIN='ubicrc32'

# The TP-Link bootloader gets its flash layout from "bootargs".
# Use this to our advantage, and:
#  1. Disable the second rootfs (usrimg2)
#  2. Extend the first rootfs (usrimg1) to include more space
#  3. Increase the baudrate to the expected 115200
tplink_sg2xxx_fix_mtdparts() {
	local args
	args="bootargs mtdparts=spi_flash:896K(boot),128K(env),6144K(sys)"
	args="$args,20480K(usrimg1@main),0K(usrimg2)"
	args="$args,4096K(usrappfs),1024K(para)\n"
	args="$args baudrate 115200"

	echo -e "$args" | fw_setenv --script -
}

# For boards that want an additional rootfs_data storage
realtek_remove_ubi_volume() {
	local ubidev ubivol

	ubidev="$(nand_find_ubi "$CI_UBIPART")"
	ubivol="$(nand_find_volume "$ubidev" "$1")"
	[ -z "$ubivol" ] || ubirmvol "/dev/$ubidev" -N "$1"
}

buffalo_wsr1500ax2s_crc32() {
	local crc

	crc="$(ubicrc32 "$1")" || return 1
	printf '%08x' $(( (crc ^ 0xffffffff) & 0xffffffff ))
}

# The bootloader restores the kernel and rootfs volumes from the second
# slot when they do not match the size and CRC variables. Prepare the
# new variables here and write them only after the volumes are flashed,
# so a failed flash leaves the old image and the old variables intact.
buffalo_wsr1500ax2s_prepare_slot0() {
	local tar_file="$1"
	local cmd board_dir kernel rootfs kernel_crc rootfs_crc

	cmd="$(identify_if_gzip "$tar_file")cat"
	board_dir="$($cmd < "$tar_file" | tar tf - | grep -m 1 '^sysupgrade-.*/$')"
	board_dir="${board_dir%/}"
	kernel="/tmp/wsr-kernel"
	rootfs="/tmp/wsr-rootfs"
	$cmd < "$tar_file" | tar xOf - "$board_dir/kernel" > "$kernel" || return 1
	$cmd < "$tar_file" | tar xOf - "$board_dir/root" > "$rootfs" || return 1
	kernel_crc="$(buffalo_wsr1500ax2s_crc32 "$kernel")" || return 1
	rootfs_crc="$(buffalo_wsr1500ax2s_crc32 "$rootfs")" || return 1

	realtek_remove_ubi_volume ubi_r1 || return 1

	printf 'kernel_sz %x\nkernel0_crc %s\nrootfs_sz %x\nrootfs0_crc %s\n' \
		"$(wc -c < "$kernel")" "$kernel_crc" \
		"$(wc -c < "$rootfs")" "$rootfs_crc" > /tmp/wsr-env || return 1
	printf 'sw_commit 0\nsw_tryactive 2\n' >> /tmp/wsr-env
	rm -f "$kernel" "$rootfs"
}

buffalo_wsr1500ax2s_do_upgrade() {
	CI_KERNPART="ubi_k0"
	CI_ROOTPART="ubi_r0"
	buffalo_wsr1500ax2s_prepare_slot0 "$1" || return 1

	sync
	nand_do_flash_file "$1" && fw_setenv --script /tmp/wsr-env && \
		nand_do_upgrade_success
	nand_do_upgrade_failed
}

platform_check_image() {
	local board=$(board_name)

	case "$board" in
	alphion,asee-1447)
		alphion_asee1447_check_slot || return 1
		;;
	draytek,g2282x)
		draytek_g2282x_set_part_name || return 1
		;;
	rotek,rx-33412)
		rotek_rx33412_check_layout || return 1
		;;
	esac

	return 0
}

# Both slots hold stock firmware. The committed one (sw_commit), which
# U-Boot boots, and an older one left over from a previous update.
# OpenWrt always installs to slot 1, so a first install is only allowed
# if the committed stock firmware is in slot 0. If it is in slot 1,
# refuse unless the user forces it with -F or changes sw_commit.
alphion_asee1447_check_slot() {
	local commit_slot

	[ "$(rootfs_type)" = "tmpfs" ] || return 0

	commit_slot=$(fw_printenv -n sw_commit 2>/dev/null)
	case "$commit_slot" in
	0)
		return 0
		;;
	1)
		echo "alphion,asee-1447: The active stock firmware is in slot 1." >&2
		echo "Installing OpenWrt will overwrite slot 1 containing the active stock firmware." >&2
		echo "Set sw_commit=0 to switch to slot 0 and retry," >&2
		echo "or use sysupgrade -F to overwrite slot 1 anyway." >&2
		return 1
		;;
	*)
		echo "alphion,asee-1447: Could not read sw_commit from U-Boot environment." >&2
		echo "Refusing to install OpenWrt." >&2
		return 1
		;;
	esac
}

# root= uses volume ID 4; keep the factory volumes in IDs 0 through 2.
rotek_rx33412_check_layout() {
	local ubidev=$(nand_find_ubi ubi)
	local part volume

	[ "$ubidev" = ubi0 ] || {
		echo "rotek,rx-33412: Expected ubi0 on the ubi partition." >&2
		return 1
	}

	# NAND recreates the kernel and rootfs at the lowest free IDs.
	# Either volume may be missing after an interrupted upgrade.
	for part in ubi_Config:0 ubi_k0:1 ubi_r0:2 ubi_k1:3 ubi_r1:4; do
		volume=$(nand_find_volume "$ubidev" "${part%:*}")
		[ "$volume" = "ubi0_${part#*:}" ] && continue
		case "$part" in
		ubi_k1:3|ubi_r1:4)
			[ -z "$volume" ] && [ ! -e "/sys/class/ubi/ubi0_${part#*:}" ] && continue
			;;
		esac
		echo "rotek,rx-33412: Unexpected UBI volume layout." >&2
		return 1
	done
	return 0
}

# Active slot is a "bootpartition" variable in the SYSINFO mtd
# partition, not standard U-Boot env. Self-upgrades the active slot
# instead of flipping it.
draytek_g2282x_set_part_name() {
	local bootpart sysinfo
	sysinfo=$(find_mtd_part SYSINFO)
	bootpart=$(sed -n 's/.*bootpartition=\([01]\).*/\1/p' "${sysinfo:-/dev/null}")
	case "$bootpart" in
	0) PART_NAME="Kernel" ;;
	1) PART_NAME="Kernel2" ;;
	*)
		echo "draytek,g2282x: could not read bootpartition from SYSINFO" >&2
		return 1
		;;
	esac
}

platform_do_upgrade() {
	local board=$(board_name)

	case "$board" in
	alphion,asee-1447|\
	eltex,rg-5520)
		platform_do_upgrade_rtl9607c_oneslot "$1"
		;;
	buffalo,wsr-1500ax2s)
		buffalo_wsr1500ax2s_do_upgrade "$1"
		;;
	draytek,g2282x)
		draytek_g2282x_set_part_name || return 1
		default_do_upgrade "$1"
		;;
	linksys,lgs328c|\
	linksys,lgs328mpc-v2|\
	linksys,lgs352c|\
	linksys,lgs352mpc-v2)
		nand_do_upgrade "$1"
		;;
	plasmacloud,esx28|\
	plasmacloud,mcx3|\
	plasmacloud,psx8|\
	plasmacloud,psx10|\
	plasmacloud,psx28)
		PART_NAME="inactive"
		platform_do_upgrade_dualboot_plasmacloud "$1"
		;;
	rotek,rx-33412)
		rotek_rx33412_check_layout || {
			nand_do_upgrade_failed
			return 1
		}
		platform_do_upgrade_rtl9607c_oneslot "$1"
		;;
	tplink,festa-fs308g-v1|\
	tplink,sg2008p-v1|\
	tplink,sg2008p-v3|\
	tplink,sg2210p-v3)
		tplink_sg2xxx_fix_mtdparts
		default_do_upgrade "$1"
		;;
	zyxel,gs1920-24hp-v2|\
	zyxel,xgs1930-28|\
	zyxel,xgs1930-28hp|\
	zyxel,xgs2220-30hp|\
	zyxel,xmg1915-10e|\
	zyxel,xmg1915-10ep|\
	zyxel,xs1930-10|\
	zyxel,xs1930-12f|\
	zyxel,xs1930-12hp)
		PART_NAME="factory"
		default_do_upgrade "$1"
		;;
	*)
		default_do_upgrade "$1"
		;;
	esac
}
