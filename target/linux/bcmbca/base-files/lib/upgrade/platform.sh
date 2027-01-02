# SPDX-License-Identifier: GPL-2.0-only

REQUIRE_IMAGE_METADATA=1
RAMFS_COPY_BIN='ubiupdatevol bcmbca-bootcheck ubicrc32 mktemp'
CI_UBIPART=image
CI_ROOTPART=rootfs_0
CI_KERNPART=kernel_0

bcmbca_check_tar() {
	local image="$1" dir="sysupgrade-genexis_xg6846b" tmp

	# Only the OpenWrt sysupgrade tar is accepted, never a factory Y3.
	[ "$(tar tf "$image" 2>/dev/null | sort)" = "$(printf '%s\n' \
		"$dir/" "$dir/CONTROL" "$dir/kernel" "$dir/root" | sort)" ] || return 1
	tmp="$(mktemp -d /tmp/bcmbca-check.XXXXXX)" || return 1
	if ! tar xOf "$image" "$dir/CONTROL" > "$tmp/CONTROL" ||
	   ! tar xOf "$image" "$dir/kernel" > "$tmp/kernel" ||
	   ! tar xOf "$image" "$dir/root" > "$tmp/root" ||
	   [ "$(cat "$tmp/CONTROL")" != "BOARD=genexis_xg6846b" ] ||
	   [ "$(identify "$tmp/root" cat)" != ubifs ] ||
	   ! bcmbca-bootcheck "$tmp/kernel"; then
		rm -rf "$tmp"
		return 1
	fi
	rm -rf "$tmp"
}

bcmbca_check_layout() {
	local ubi="$1" id expected count=0 volume

	[ -n "$ubi" ] || return 1
	for volume in /sys/class/ubi/${ubi}_*; do
		[ -f "$volume/name" ] && count=$((count + 1))
	done
	[ "$count" = 4 ] || return 1
	for id in 0 1 2 10; do
		case "$id" in
		0) expected=rootfs_0 ;;
		1) expected=METADATA ;;
		2) expected=METADATACOPY ;;
		10) expected=kernel_0 ;;
		esac
		[ "$(cat /sys/class/ubi/${ubi}_$id/name 2>/dev/null)" = "$expected" ] || return 1
	done
	[ "$(cat /sys/class/ubi/${ubi}_0/type)" = dynamic ] &&
	[ "$(cat /sys/class/ubi/${ubi}_10/type)" = static ]
}

platform_check_image() {
	case "$(board_name)" in
	asus,rt-ax55)
		bcmbca_slot_check_image "$@"
		return
		;;
	esac

	[ "$(board_name)" = "genexis,xg6846b" ] || return 1
	bcmbca_check_layout "$(nand_find_ubi image)" || {
		echo "Unsupported flash layout: install the OpenWrt factory image through CFE first."
		return 1
	}
	bcmbca_check_tar "$1" || {
		echo "Invalid XG6846B sysupgrade archive or CFE boot bundle."
		return 1
	}
}

bcmbca_upgrade() {
	local image="$1" ubi dir="sysupgrade-genexis_xg6846b"
	local tmp="/tmp/bcmbca-upgrade" kernel_size root_size

	ubi="$(nand_find_ubi image)"
	bcmbca_check_layout "$ubi" || return 1
	mkdir -p "$tmp" || return 1
	tar xOf "$image" "$dir/kernel" > "$tmp/kernel" || return 1
	tar xOf "$image" "$dir/root" > "$tmp/root" || return 1
	bcmbca-bootcheck "$tmp/kernel" || return 1
	[ "$(identify "$tmp/root" cat)" = ubifs ] || return 1
	kernel_size="$(wc -c < "$tmp/kernel")"
	root_size="$(wc -c < "$tmp/root")"
	[ "$kernel_size" -le "$(( $(cat /sys/class/ubi/${ubi}_10/reserved_ebs) * $(cat /sys/class/ubi/${ubi}_10/usable_eb_size) ))" ] || return 1
	[ "$root_size" -le "$(( $(cat /sys/class/ubi/${ubi}_0/reserved_ebs) * $(cat /sys/class/ubi/${ubi}_0/usable_eb_size) ))" ] || return 1
	ubi_mknod /sys/class/ubi/${ubi}_0
	ubi_mknod /sys/class/ubi/${ubi}_10

	# Keep the volume table, fixed IDs, CFE metadata and kernel reservation.
	# CFE RAM is embedded in the checked bundle and must never be omitted.
	ubiupdatevol "/dev/${ubi}_0" "$tmp/root" || return 1
	ubiupdatevol "/dev/${ubi}_10" "$tmp/kernel" || return 1
	rm -rf "$tmp"
	nand_do_restore_config || return 1
	sync
}

platform_do_upgrade() {
	case "$(board_name)" in
	asus,rt-ax55)
		bcmbca_slot_upgrade "$1"
		return
		;;
	esac

	if ! bcmbca_upgrade "$1"; then
		echo "Upgrade failed. Keep power on; opening a recovery shell on the serial console."
		# Never automatically reboot with an incomplete CFE RAM volume.
		# Normal console services have already been killed by sysupgrade.
		while :; do
			/bin/ash -i < /dev/console > /dev/console 2>&1
			sleep 1
		done
	fi
}

# Sysupgrade for CFE booted devices with two pureUBI firmware slots.
#
# The partition parser names the slot CFE booted from "firmware" and the
# other one "backup". The UBI image is written to "backup" and then made the
# slot CFE boots by rewriting its METADATA and METADATACOPY volumes: CFE
# prefers the slot with the higher "cferam.000" sequence number as long as
# that slot is committed. Until then the running slot stays preferred, so an
# interrupted upgrade boots the old firmware again.
#
# The metadata record format is described in the target's
# image/bcmbca-cfe-image.py.
#
# nand.sh works on the volumes named by CI_UBIPART, CI_ROOTPART and
# CI_KERNPART, which are set above for the single-bank layout. The
# functions below set them for the inactive slot with local, which also
# covers the nand.sh functions they call.

BCMBCA_BOOTFS=filestruct_full.bin

bcmbca_hex() {
	hexdump -v -e '1/1 "%02x"'
}

bcmbca_unhex() {
	printf "$(echo "$1" | sed 's/../\\x&/g')"
}

# crc of the bytes in hex string $1
bcmbca_crc() {
	local crc="$(bcmbca_unhex "$1" | ubicrc32)"

	echo "${crc#0x}"
}

# List the records of metadata volume $1 as "<name> <data>" lines, both in
# hex, the name including its NUL.
bcmbca_meta_list() {
	local hex="$(dd if="$1" bs=2048 count=1 2>/dev/null | bcmbca_hex)"
	local next nlen

	while [ ${#hex} -ge 32 ]; do
		next=$((0x${hex:0:8}))
		[ $next -gt 0 ] && [ $((8 + next * 2)) -le ${#hex} ] || return 0
		[ "$(bcmbca_crc ${hex:0:24})" = "${hex:24:8}" ] || return 1
		nlen=$((0x${hex:8:8} - 8))
		echo "${hex:32:nlen*2} ${hex:32+nlen*2:0x${hex:16:8}*2}"
		hex="${hex:8+next*2}"
	done
}

# Encode a record with name $1 and data $2, as hex
bcmbca_meta_record() {
	local name="$(printf '%s' "$1" | bcmbca_hex)00"
	local data="$(printf '%s' "$2" | bcmbca_hex)"
	local hdr="$(printf '%08x%08x%08x' $((16 + (${#name} + ${#data}) / 2)) \
		$((8 + ${#name} / 2)) $((${#data} / 2)))"

	echo "$hdr$(bcmbca_crc $hdr)$name$data$(bcmbca_crc $name$data)"
}

# Print the cferam.000 sequence number of the slot attached as UBI device $1.
bcmbca_slot_seq() {
	local key="$(printf 'cferam.000' | bcmbca_hex)00"
	local vol data

	for vol in METADATA METADATACOPY; do
		vol="$(nand_find_volume $1 $vol)"
		[ -n "$vol" ] || continue
		data="$(bcmbca_meta_list /dev/$vol | sed -n "s/^$key //p")"
		case "$data" in
		3[0-9]3[0-9]3[0-9])
			# the leading 1 keeps ash from reading the digits as octal
			echo $((1${data:1:1}${data:3:1}${data:5:1} - 1000))
			return 0
			;;
		esac
	done
	return 1
}

# Commit the slot attached as UBI device $1 with sequence number $2, in both
# metadata volumes. The records are those of the images we build.
bcmbca_slot_commit() {
	local meta="$(nand_find_volume $1 METADATA)"
	local copy="$(nand_find_volume $1 METADATACOPY)"
	local out ret

	[ -n "$meta" ] && [ -n "$copy" ] || return 1
	out="$(mktemp /tmp/bcmbca-metadata.XXXXXX)" || return 1

	bcmbca_unhex "$(bcmbca_meta_record committed 1)$(bcmbca_meta_record \
		cferam.000 $(printf '%03d' $2))$(bcmbca_meta_record squash 1)00000000" \
		> "$out"
	ubiupdatevol /dev/$meta "$out" && ubiupdatevol /dev/$copy "$out"
	ret=$?
	rm -f "$out"
	return $ret
}

# Check that all volumes CFE and OpenWrt need are there. The first open of
# the static boot file volume makes UBI check its data CRC.
bcmbca_slot_check() {
	local name vol

	for name in METADATA METADATACOPY rootfs rootfs_data; do
		[ -n "$(nand_find_volume $1 $name)" ] || {
			v "volume $name is missing"
			return 1
		}
	done
	vol="$(nand_find_volume $1 $BCMBCA_BOOTFS)"
	[ -n "$vol" ] && : < /dev/$vol &&
		[ "$(cat /sys/class/ubi/$vol/corrupted)" = 0 ] || {
		v "volume $BCMBCA_BOOTFS is missing or corrupted"
		return 1
	}
}

bcmbca_slot_check_image() {
	[ "$#" -gt 1 ] && return 1

	[ "$(get_magic_long "$1")" = 55424923 ] || {
		v "Invalid image, a UBI image is required"
		return 1
	}
	[ -n "$(find_mtd_index backup)" ] || {
		v "Cannot find the inactive firmware slot"
		return 1
	}
}

bcmbca_slot_upgrade() {
	local CI_UBIPART=backup CI_ROOTPART=rootfs CI_KERNPART=kernel
	local seq ubidev

	seq="$(bcmbca_slot_seq "$(nand_find_ubi firmware)")" || {
		v "Cannot read the sequence number of the running slot"
		return 1
	}
	seq=$(((seq + 1) % 1000))

	# ubiformat needs a whole number of erase blocks, drop the fwtool trailer
	fwtool -q -t -s /dev/null "$1"
	fwtool -q -t -i /dev/null "$1"

	sync
	nand_upgrade_ubinized "$1" cat || return 1
	ubidev="$(nand_find_ubi backup)"
	bcmbca_slot_check $ubidev || return 1
	nand_do_restore_config || return 1
	bcmbca_slot_commit $ubidev $seq || {
		v "Cannot update the slot metadata"
		return 1
	}
	v "The new firmware will boot from slot sequence $seq"
}
