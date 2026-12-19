RAMFS_COPY_BIN='fitblk fit_check_sign tr mktemp cmp'

REQUIRE_IMAGE_METADATA=1

# Vendor layout: DSD at 0x400000, followed by the EEPROM at block + 0x5000.
# The factory UBI volume is a 64 KiB static image with the EEPROM at 0,
# WAN MAC at 0x5000 and LAN MAC at 0x6000.
GEMTEK_BLOCK_SIZE=$((0x1000))
GEMTEK_DSD_BASE=$((0x400000))
GEMTEK_EEPROM_DELTA=$((0x5000))
GEMTEK_EEPROM_DATA_SIZE=$((0x1e00))
GEMTEK_FACTORY_SIZE=$((0x10000))
GEMTEK_WAN_OFFSET=$((0x5000))
GEMTEK_LAN_OFFSET=$((0x6000))
GEMTEK_FAN_OFFSET=$((0x7000))
GEMTEK_SERIAL_OFFSET=$((0x8000))

gemtek_factory_valid() {
	local vol="$1"
	local off mac

	[ "$(hexdump -v -n 2 -e '2/1 "%02x"' "$vol")" = "9079" ] || return 1

	for off in "$GEMTEK_WAN_OFFSET" "$GEMTEK_LAN_OFFSET"; do
		mac="$(hexdump -v -s $((off)) -n 6 -e '6/1 "%02x"' "$vol")"
		case "$mac" in
		000000000000|ffffffffffff|?[13579bdf]*)
			return 1
			;;
		esac
	done
}

gemtek_mac_bytes() {
	local mac="$1" b oct IFS=:

	for b in $mac; do
		oct="$(printf '%03o' "$((0x$b))")"
		# POSIX printf has no \xHH; the \NNN octal escape works in dash
		# and BusyBox. \0NNN is only understood by %b.
		printf "\\$oct"
	done
}

# NAND bad-block relocation can move the provisioned DSD and EEPROM by whole
# erase blocks. Scan the vendor area instead of assuming fixed offsets.
# Results are returned in the GEMTEK_DSD_* and GEMTEK_EEPROM_OFFSET globals.
gemtek_scan_vendor() {
	local mtd="$1" ebs="$2" size="$3"
	local off dsd count=0

	GEMTEK_DSD_OFFSET=-1
	GEMTEK_DSD_CANDIDATES=
	GEMTEK_DSD_DATA=
	GEMTEK_DSD_WAN=
	GEMTEK_DSD_LAN=
	GEMTEK_DSD_FAN=
	GEMTEK_DSD_SERIAL=

	off=$GEMTEK_DSD_BASE
	while [ "$off" -lt "$size" ]; do
		dsd="$(dd if="$mtd" bs=$GEMTEK_BLOCK_SIZE skip=$((off / GEMTEK_BLOCK_SIZE)) count=1 2>/dev/null | tr -c ' -~' '\n')"
		if printf '%s\n' "$dsd" | grep -q '^wan_mac=' &&
		   printf '%s\n' "$dsd" | grep -q '^lan_mac=' &&
		   printf '%s\n' "$dsd" | grep -q '^fan_id=' &&
		   printf '%s\n' "$dsd" | grep -q '^serial_number='; then
			count=$((count + 1))
			GEMTEK_DSD_OFFSET=$off
			GEMTEK_DSD_CANDIDATES="$GEMTEK_DSD_CANDIDATES$(printf '0x%x ' "$off")"
			GEMTEK_DSD_DATA=$dsd
		fi
		off=$((off + ebs))
	done

	[ "$count" -eq 1 ] || return 1
	GEMTEK_DSD_WAN="$(printf '%s\n' "$GEMTEK_DSD_DATA" | sed -n '/^wan_mac=/{s///p;q}')"
	GEMTEK_DSD_LAN="$(printf '%s\n' "$GEMTEK_DSD_DATA" | sed -n '/^lan_mac=/{s///p;q}')"
	GEMTEK_DSD_FAN="$(printf '%s\n' "$GEMTEK_DSD_DATA" | sed -n '/^fan_id=/{s///p;q}')"
	GEMTEK_DSD_SERIAL="$(printf '%s\n' "$GEMTEK_DSD_DATA" | sed -n '/^serial_number=/{s///p;q}')"
}

gemtek_find_eeprom() {
	local mtd="$1" ebs="$2" size="$3" preferred="${4:-}"
	local off candidate count=0

	GEMTEK_EEPROM_OFFSET=-1
	GEMTEK_EEPROM_CANDIDATES=
	if [ -n "$preferred" ] && [ "$preferred" -lt "$size" ] &&
	   [ "$(hexdump -v -s "$preferred" -n 2 -e '2/1 "%02x"' "$mtd" 2>/dev/null)" = "9079" ]; then
		GEMTEK_EEPROM_OFFSET=$preferred
		return 0
	fi

	off=$GEMTEK_DSD_BASE
	while [ "$off" -lt "$size" ]; do
		candidate=$((off + GEMTEK_EEPROM_DELTA))
		if [ "$candidate" -lt "$size" ] &&
		   [ "$(hexdump -v -s "$candidate" -n 2 -e '2/1 "%02x"' "$mtd" 2>/dev/null)" = "9079" ]; then
			GEMTEK_EEPROM_OFFSET=$candidate
			GEMTEK_EEPROM_CANDIDATES="$GEMTEK_EEPROM_CANDIDATES$(printf '0x%x ' "$candidate")"
			count=$((count + 1))
		fi
		off=$((off + ebs))
	done

	[ "$count" -eq 1 ]
}

# rootfs_data normally takes every LEB left after sysupgrade. Reclaim one for
# the factory volume when it is missing entirely, not just empty.
gemtek_make_factory_space() {
	local ubidev="$1" vol reserved leb

	[ "$(cat "/sys/class/ubi/$ubidev/avail_eraseblocks")" -eq 0 ] || return 0
	vol="$(nand_find_volume "$ubidev" rootfs_data)"
	[ -n "$vol" ] || return 1
	reserved="$(cat "/sys/class/ubi/$vol/reserved_ebs")"
	[ "$reserved" -gt 1 ] || return 1
	# rootfs_data is UBIFS, which cannot shrink, so cutting its last LEB
	# invalidates the filesystem. That is acceptable here: sysupgrade
	# recreates the volume right after this function returns, and stage2
	# never mounts it.
	leb="$(cat "/sys/class/ubi/$vol/usable_eb_size")"
	ubirsvol "/dev/$ubidev" -n "${vol##*_}" -s $(((reserved - 1) * leb))
}

# The factory volume (MT7996 EEPROM and the MAC addresses) is built from the
# vendor partition, which the install leaves untouched. Rebuild it when it is
# missing or empty, as after the chainloader formatted the ubi partition.
gemtek_prepare_factory() {
	local ubidev vol volid voltype reserved usable recreate mtd mtd_name ebs size eeprom wan lan fan serial mac
	local blob eeprom_blob

	ubidev="$(nand_find_ubi ubi)" || return 0
	vol="$(nand_find_volume "$ubidev" factory)"
	[ -n "$vol" ] && gemtek_factory_valid "/dev/$vol" && return 0

	mtd="$(find_mtd_index vendor)"
	[ -n "$mtd" ] || return 0
	mtd="/dev/mtd$mtd"
	mtd_name=${mtd#/dev/}
	ebs="$(cat "/sys/class/mtd/$mtd_name/erasesize")"
	size="$(cat "/sys/class/mtd/$mtd_name/size")"
	case "$ebs" in ''|*[!0-9]*|0)
		v "factory: invalid erase size '$ebs', not rebuilding"
		return 0
		;;
	esac
	case "$size" in ''|*[!0-9]*)
		v "factory: invalid vendor size '$size', not rebuilding"
		return 0
		;;
	esac
	[ "$size" -gt "$GEMTEK_DSD_BASE" ] || {
		v "factory: vendor partition is too small ($size bytes), not rebuilding"
		return 0
	}

	gemtek_scan_vendor "$mtd" "$ebs" "$size" || {
		v "factory: DSD candidates: ${GEMTEK_DSD_CANDIDATES:-none}, not rebuilding"
		return 0
	}
	wan=$GEMTEK_DSD_WAN
	lan=$GEMTEK_DSD_LAN
	fan=$GEMTEK_DSD_FAN
	serial=$GEMTEK_DSD_SERIAL

	case "$serial" in
	XR1710G*) ;;
	*)
		v "factory: serial number '$serial' does not match, not rebuilding"
		return 0
		;;
	esac

	for mac in "$wan" "$lan"; do
		printf '%s\n' "$mac" | grep -qE '^[0-9A-Fa-f]{2}(:[0-9A-Fa-f]{2}){5}$' || {
			v "factory: invalid MAC '$mac' in the vendor partition, not rebuilding"
			return 0
		}
	done

	gemtek_find_eeprom "$mtd" "$ebs" "$size" "$((GEMTEK_DSD_OFFSET + GEMTEK_EEPROM_DELTA))" || {
		v "factory: EEPROM candidates: ${GEMTEK_EEPROM_CANDIDATES:-none}, not rebuilding"
		return 0
	}
	eeprom=$GEMTEK_EEPROM_OFFSET

	# Build the image from fresh temporary files, so that a failed read can
	# never fall back to a stale one. mktemp has to be present in the ramfs
	# stage2 builds, which is what RAMFS_COPY_BIN at the top of this file is
	# for.
	eeprom_blob="$(mktemp /tmp/factory.XXXXXX)" || {
		v "factory: cannot create a temporary file, not rebuilding"
		return 0
	}
	blob="$(mktemp /tmp/factory-image.XXXXXX)" || {
		v "factory: cannot create a temporary file, not rebuilding"
		rm -f "$eeprom_blob"
		return 0
	}

	# Copy the EEPROM through a file rather than a pipe: the exit status of
	# "dd | dd" is the one of the second dd, so a short read from NAND would
	# go unnoticed. Check the read itself and its length; a read that returns
	# the full length after an uncorrectable ECC error still passes, so this
	# detects a truncated read, not corruption.
	if ! dd if="$mtd" of="$eeprom_blob" bs=512 skip=$((eeprom / 512)) count=$((GEMTEK_EEPROM_DATA_SIZE / 512)) 2>/dev/null ||
		[ "$(wc -c < "$eeprom_blob")" -ne "$GEMTEK_EEPROM_DATA_SIZE" ]; then
		v "factory: incomplete EEPROM read, not rebuilding"
		rm -f "$eeprom_blob" "$blob"
		return 0
	fi

	if ! {
		dd if=/dev/zero of="$blob" bs=$GEMTEK_BLOCK_SIZE count=$((GEMTEK_FACTORY_SIZE / GEMTEK_BLOCK_SIZE)) 2>/dev/null &&
		[ "$(wc -c < "$blob")" -eq "$GEMTEK_FACTORY_SIZE" ] &&
		dd if="$eeprom_blob" of="$blob" bs=512 conv=notrunc 2>/dev/null &&
		[ "$(gemtek_mac_bytes "$wan" | wc -c)" -eq 6 ] &&
		[ "$(gemtek_mac_bytes "$lan" | wc -c)" -eq 6 ] &&
		gemtek_mac_bytes "$wan" | dd of="$blob" bs=$GEMTEK_BLOCK_SIZE seek=$((GEMTEK_WAN_OFFSET / GEMTEK_BLOCK_SIZE)) conv=notrunc 2>/dev/null &&
		gemtek_mac_bytes "$lan" | dd of="$blob" bs=$GEMTEK_BLOCK_SIZE seek=$((GEMTEK_LAN_OFFSET / GEMTEK_BLOCK_SIZE)) conv=notrunc 2>/dev/null &&
		printf '%s' "$fan" | dd of="$blob" bs=$GEMTEK_BLOCK_SIZE seek=$((GEMTEK_FAN_OFFSET / GEMTEK_BLOCK_SIZE)) conv=notrunc 2>/dev/null &&
		printf '%s' "$serial" | dd of="$blob" bs=$GEMTEK_BLOCK_SIZE seek=$((GEMTEK_SERIAL_OFFSET / GEMTEK_BLOCK_SIZE)) conv=notrunc 2>/dev/null &&
		[ "$(wc -c < "$blob")" -eq "$GEMTEK_FACTORY_SIZE" ] &&
		gemtek_factory_valid "$blob"
	}; then
		v "factory: failed to build a complete image, not rebuilding"
		rm -f "$eeprom_blob" "$blob"
		return 0
	fi
	rm -f "$eeprom_blob"

	# The kernel only checks the volume capacity on update, not data_bytes,
	# so a static volume can be written in place even when it is still
	# empty. Keeping it avoids a window without a factory volume, which
	# makes airoha_eth defer its probe. A dynamic or undersized volume has
	# to be recreated instead.
	recreate=1
	if [ -n "$vol" ]; then
		voltype="$(cat "/sys/class/ubi/$vol/type")"
		reserved="$(cat "/sys/class/ubi/$vol/reserved_ebs")"
		usable="$(cat "/sys/class/ubi/$vol/usable_eb_size")"
		if [ "$voltype" = "static" ] &&
		   [ "$reserved" -ge 1 ] &&
		   [ "$usable" -ge "$GEMTEK_FACTORY_SIZE" ]; then
			recreate=0
		fi
	fi

	if [ "$recreate" = 0 ]; then
		v "factory: updating the existing static volume in place"
	fi
	if [ "$recreate" = 1 ]; then
		if [ -n "$vol" ]; then
			volid=${vol##*_}
			if ! ubirmvol "/dev/$ubidev" -n "$volid"; then
				v "factory: cannot remove the invalid volume, not rebuilding"
				rm -f "$blob"
				return 0
			fi
			vol=
		fi
		if ! gemtek_make_factory_space "$ubidev"; then
			v "factory: no free eraseblock for the volume, not rebuilding"
			rm -f "$blob"
			return 0
		fi
		if ! ubimkvol "/dev/$ubidev" -N factory -t static -s $GEMTEK_FACTORY_SIZE; then
			v "factory: cannot create the volume, not rebuilding"
			rm -f "$blob"
			return 0
		fi
	fi
	vol="$(nand_find_volume "$ubidev" factory)"
	if [ -z "$vol" ] || ! ubiupdatevol "/dev/$vol" "$blob"; then
		v "factory: cannot write the volume, not rebuilding"
		rm -f "$blob"
		return 0
	fi
	# Compare the exact bytes we built with the first 64 KiB of the volume.
	# The MAC-only validator above is only a fast path for existing volumes.
	if ! dd if="/dev/$vol" bs=$GEMTEK_BLOCK_SIZE count=$((GEMTEK_FACTORY_SIZE / GEMTEK_BLOCK_SIZE)) 2>/dev/null | cmp -s - "$blob"; then
		# Truncate rather than remove: an absent volume makes airoha_eth
		# defer its probe, while an empty one only loses the calibration
		# data until the next sysupgrade retries.
		v "factory: rebuilt volume does not match the image, truncating it"
		ubiupdatevol -t "/dev/$vol" 2>/dev/null
		rm -f "$blob"
		return 0
	fi

	v "factory: rebuilt from DSD at $(printf '0x%x' "$GEMTEK_DSD_OFFSET") and EEPROM at $(printf '0x%x' "$eeprom") (WAN $wan, LAN $lan)"
	rm -f "$blob"
}

nokia_initial_setup()
{
	[ "$(rootfs_type)" = "tmpfs" ] || return 0

	fw_setenv bootcmd "flash read 0xc0000 0x800000 0x85000000; bootm 0x85000000"
}

platform_check_image() {
	local board=$(board_name)

	[ "$#" -gt 1 ] && return 1

	case "$board" in
	gemtek,xr1710g-ubi|\
	nokia,xg-040g-md-ubi|\
	quantum,q1000k-ubi)
		fit_check_image "$1"
		return $?
		;;
	nokia,xg-040g-md)
		nand_do_platform_check "$board" "$1"
		return $?
		;;
	esac

	return 0
}

platform_do_upgrade() {
	local board=$(board_name)

	case "$board" in
		gemtek,w1700k-ubi|\
		nokia,xg-040g-md-ubi|\
		quantum,q1000k-ubi)
			fit_do_upgrade "$1"
			;;
		gemtek,xr1710g-ubi)
			gemtek_prepare_factory
			fit_do_upgrade "$1"
			;;
		*)
			nand_do_upgrade "$1"
			;;
	esac
}

platform_pre_upgrade() {
	local board=$(board_name)

	case "$board" in
	nokia,xg-040g-md)
		nokia_initial_setup
		;;
	*)
		;;
	esac
}
