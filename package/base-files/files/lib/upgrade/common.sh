RAM_ROOT=/tmp/root

export BACKUP_FILE=sysupgrade.tgz	# file extracted by preinit

[ -x /usr/bin/ldd ] || ldd() { LD_TRACE_LOADED_OBJECTS=1 $*; }
libs() { ldd $* 2>/dev/null | sed -E 's/(.* => )?(.*) .*/\2/'; }

install_file() { # <file> [ <file> ... ]
	local target dest dir
	for file in "$@"; do
		if [ -L "$file" ]; then
			target="$(readlink -f "$file")"
			dest="$RAM_ROOT/$file"
			[ ! -f "$dest" ] && {
				dir="$(dirname "$dest")"
				mkdir -p "$dir"
				ln -s "$target" "$dest"
			}
			file="$target"
		fi
		dest="$RAM_ROOT/$file"
		[ -f "$file" -a ! -f "$dest" ] && {
			dir="$(dirname "$dest")"
			mkdir -p "$dir"
			cp "$file" "$dest"
		}
	done
}

install_bin() {
	local src files
	src=$1
	files=$1
	[ -x "$src" ] && files="$src $(libs $src)"
	install_file $files
}

run_hooks() {
	local arg="$1"; shift
	for func in "$@"; do
		eval "$func $arg"
	done
}

ask_bool() {
	local default="$1"; shift;
	local answer="$default"

	[ "$INTERACTIVE" -eq 1 ] && {
		case "$default" in
			0) echo -n "$* (y/N): ";;
			*) echo -n "$* (Y/n): ";;
		esac
		read answer
		case "$answer" in
			y*) answer=1;;
			n*) answer=0;;
			*) answer="$default";;
		esac
	}
	[ "$answer" -gt 0 ]
}

_v() {
	[ -n "$VERBOSE" ] && [ "$VERBOSE" -ge 1 ] && echo "$*" >&2
}

v() {
	_v "$(date) upgrade: $@"
	logger -p info -t upgrade "$@"
}

json_string() {
	local v="$1"
	v="${v//\\/\\\\}"
	v="${v//\"/\\\"}"
	echo "\"$v\""
}

rootfs_type() {
	/bin/mount | awk '($3 ~ /^\/$/) && ($5 !~ /rootfs/) { print $5 }'
}

get_image() { # <source> [ <command> ]
	local from="$1"
	local cmd="$2"

	if [ -z "$cmd" ]; then
		local magic="$(dd if="$from" bs=2 count=1 2>/dev/null | hexdump -n 2 -e '1/1 "%02x"')"
		case "$magic" in
			1f8b) cmd="busybox zcat";;
			*) cmd="cat";;
		esac
	fi

	$cmd <"$from"
}

get_image_dd() {
	local from="$1"; shift

	(
		exec 3>&2
		( exec 3>&2; get_image "$from" 2>&1 1>&3 | grep -v -F ' Broken pipe'     ) 2>&1 1>&3 \
			| ( exec 3>&2; dd "$@" 2>&1 1>&3 | grep -v -E ' records (in|out)') 2>&1 1>&3
		exec 3>&-
	)
}

get_magic_word() {
	(get_image "$@" | dd bs=2 count=1 | hexdump -v -n 2 -e '1/1 "%02x"') 2>/dev/null
}

get_magic_long() {
	(get_image "$@" | dd bs=4 count=1 | hexdump -v -n 4 -e '1/1 "%02x"') 2>/dev/null
}

get_magic_gpt() {
	(get_image "$@" | dd bs=8 count=1 skip=64) 2>/dev/null
}

get_magic_vfat() {
	(get_image "$@" | dd bs=3 count=1 skip=18) 2>/dev/null
}

get_magic_fat32() {
	(get_image "$@" | dd bs=1 count=5 skip=82) 2>/dev/null
}

identify_magic_long() {
	local magic=$1
	case "$magic" in
		"55424923")
			echo "ubi"
			;;
		"31181006")
			echo "ubifs"
			;;
		"68737173")
			echo "squashfs"
			;;
		"d00dfeed")
			echo "fit"
			;;
		"4349"*)
			echo "combined"
			;;
		"1f8b"*)
			echo "gzip"
			;;
		*)
			echo "unknown $magic"
			;;
	esac
}

part_magic_efi() {
	local magic=$(get_magic_gpt "$@")
	[ "$magic" = "EFI PART" ]
}

part_magic_fat() {
	local magic=$(get_magic_vfat "$@")
	local magic_fat32=$(get_magic_fat32 "$@")
	[ "$magic" = "FAT" ] || [ "$magic_fat32" = "FAT32" ]
}

export_bootdevice() {
	local cmdline uuid blockdev uevent line class
	local MAJOR MINOR DEVNAME DEVTYPE DISKSEQ PARTN
	local rootpart="$(cmdline_get_var root)"

	case "$rootpart" in
		PARTUUID=[a-f0-9][a-f0-9][a-f0-9][a-f0-9][a-f0-9][a-f0-9][a-f0-9][a-f0-9]-[a-f0-9][a-f0-9])
			uuid="${rootpart#PARTUUID=}"
			uuid="${uuid%-[a-f0-9][a-f0-9]}"
			for blockdev in $(find /dev -type b); do
				set -- $(dd if=$blockdev bs=1 skip=440 count=4 2>/dev/null | hexdump -v -e '4/1 "%02x "')
				if [ "$4$3$2$1" = "$uuid" ]; then
					uevent="/sys/class/block/${blockdev##*/}/uevent"
					break
				fi
			done
		;;
		PARTUUID=????????-????-????-????-??????????0?/PARTNROFF=1 | \
		PARTUUID=????????-????-????-????-??????????0?)
			uuid="${rootpart#PARTUUID=}"
			uuid="${uuid%/PARTNROFF=1}"
			uuid="${uuid%0?}00"
			for disk in $(find /dev -type b); do
				set -- $(dd if=$disk bs=1 skip=568 count=16 2>/dev/null | hexdump -v -e '8/1 "%02x "" "2/1 "%02x""-"6/1 "%02x"')
				if [ "$4$3$2$1-$6$5-$8$7-$9" = "$uuid" ]; then
					uevent="/sys/class/block/${disk##*/}/uevent"
					break
				fi
			done
		;;
		/dev/*)
			uevent="/sys/class/block/${rootpart##*/}/../uevent"
		;;
		0x[a-f0-9][a-f0-9][a-f0-9] | 0x[a-f0-9][a-f0-9][a-f0-9][a-f0-9] | \
		[a-f0-9][a-f0-9][a-f0-9] | [a-f0-9][a-f0-9][a-f0-9][a-f0-9])
			rootpart=0x${rootpart#0x}
			for class in /sys/class/block/*; do
				while read line; do
					export -n "$line"
				done < "$class/uevent"
				if [ $((rootpart/256)) = $MAJOR -a $((rootpart%256)) = $MINOR ]; then
					uevent="$class/../uevent"
				fi
			done
		;;
	esac

	if [ -e "$uevent" ]; then
		while read line; do
			export -n "$line"
		done < "$uevent"
		export BOOTDEV_DISKSEQ=$DISKSEQ
		return 0
	fi

	return 1
}

export_partdevice() {
	local var="$1" partn="$2"
	local uevent line MAJOR MINOR DEVNAME DEVTYPE DISKSEQ PARTN

	for uevent in /sys/class/block/*/uevent; do
		while read line; do
			export -n "$line"
		done < "$uevent"
		if [ "$BOOTDEV_DISKSEQ" = "$DISKSEQ" -a -b "/dev/$DEVNAME" ]; then
			if [ "$PARTN" = "$partn" -a "$DEVTYPE" = "partition" ] || [ "$partn" = "0" -a "$DEVTYPE" = "disk" ]; then
				export "$var=$DEVNAME"
				return 0
			fi
		fi
	done

	return 1
}

hex_le32_to_cpu() {
	[ "$(echo 01 | hexdump -v -n 2 -e '/2 "%x"')" = "3031" ] && {
		echo "${1:0:2}${1:8:2}${1:6:2}${1:4:2}${1:2:2}"
		return
	}
	echo "$@"
}

get_partitions() { # <device> <filename>
	local disk="$1"
	local filename="$2"

	if [ -b "$disk" -o -f "$disk" ]; then
		v "Reading partition table from $filename..."

		local magic=$(dd if="$disk" bs=2 count=1 skip=255 2>/dev/null)
		if [ "$magic" != $'\x55\xAA' ]; then
			v "Invalid partition table on $disk"
			exit
		fi

		rm -f "/tmp/partmap.$filename"

		local part
		part_magic_efi "$disk" && {
			#export_partdevice will fail when partition number is greater than 15, as
			#the partition major device number is not equal to the disk major device number
			for part in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
				set -- $(hexdump -v -n 48 -s "$((0x380 + $part * 0x80))" -e '4/4 "%08x"" "4/4 "%08x"" "4/4 "0x%08X "' "$disk")

				local type="$1"
				local lba="$(( $(hex_le32_to_cpu $4) * 0x100000000 + $(hex_le32_to_cpu $3) ))"
				local end="$(( $(hex_le32_to_cpu $6) * 0x100000000 + $(hex_le32_to_cpu $5) ))"
				local num="$(( $end - $lba + 1 ))"

				[ "$type" = "00000000000000000000000000000000" ] && continue

				printf "%2d %5d %7d\n" $part $lba $num >> "/tmp/partmap.$filename"
			done
		} || {
			for part in 1 2 3 4; do
				set -- $(hexdump -v -n 12 -s "$((0x1B2 + $part * 16))" -e '3/4 "0x%08X "' "$disk")

				local type="$(( $(hex_le32_to_cpu $1) % 256))"
				local lba="$(( $(hex_le32_to_cpu $2) ))"
				local num="$(( $(hex_le32_to_cpu $3) ))"

				[ $type -gt 0 ] || continue

				printf "%2d %5d %7d\n" $part $lba $num >> "/tmp/partmap.$filename"
			done
		}
	fi
}

indicate_upgrade() {
	. /etc/diag.sh
	set_state upgrade
}

# Flash firmware to MTD partition
#
# $(1): path to image
# $(2): (optional) pipe command to extract firmware, e.g. dd bs=n skip=m
default_do_upgrade() {
	sync
	echo 3 > /proc/sys/vm/drop_caches
	if [ -n "$UPGRADE_BACKUP" ]; then
		get_image "$1" "$2" | mtd $MTD_ARGS $MTD_CONFIG_ARGS -j "$UPGRADE_BACKUP" write - "${PART_NAME:-image}"
	else
		get_image "$1" "$2" | mtd $MTD_ARGS write - "${PART_NAME:-image}"
	fi
	[ $? -ne 0 ] && exit 1
}

# Read a device-tree property from /sys/firmware/device-tree and print it.
# String-list properties (multiple NUL-terminated entries) are emitted one
# entry per line, which makes them safe to iterate with "for".  A property may
# be passed either as a path under the live tree or as a plain node/property
# path (it is resolved under /sys/firmware/device-tree/base when not absolute).
# Prints nothing and returns 1 if the property does not exist.
dt_read_prop() { # <sysfs property path>
	local p="$1"
	case "$p" in
		/*) ;;
		*) p="/sys/firmware/device-tree/base/$p" ;;
	esac
	[ -e "$p" ] || return 1
	tr '\0' '\n' < "$p" 2>/dev/null | sed '/^$/d'
}

# Locate the on-disk FIT image for DEVICE_DTBO_SUPPORT=1 devices.  The exact
# location is target specific; allow an explicit override via $DTBO_FIT and
# otherwise probe the conventional OpenWrt FIT boot locations.  Prints the path
# and returns 0 when found, otherwise returns 1.
find_dtbo_fit() {
	local fit
	[ -n "$DTBO_FIT" ] && [ -e "$DTBO_FIT" ] && { echo "$DTBO_FIT"; return 0; }
	for fit in /dev/fit0 /boot/openwrt.fit /boot/firmware.fit /boot/fit.itb; do
		[ -e "$fit" ] && { echo "$fit"; return 0; }
	done
	return 1
}

# Recover the DTBO overlays of a DEVICE_DTBO_SUPPORT=1 build from the running
# system.  Every overlay is staged by mkits.sh's -O option as an fdt-<name> FIT
# image (the base device tree is always fdt-1, produced by -d).  The runtime
# helper must recover *all* overlays the bootloader can apply -- not just the
# single configuration reported in /chosen/u-boot,bootconf -- so a board whose
# overlays live in the FIT can re-create a generated image that still offers
# every one of them.  Each stored fdt-<name> overlay (everything but fdt-1) is
# extracted from the on-disk FIT with dumpimage and emitted as "name:file",
# comma-joined into a single DTBO="..." assignment.  Best effort: returns 1 (no
# output) when the FIT, dumpimage or any overlay blob is unavailable.
get_dtbo_list_fit() {
	local fit list out= idx name ovname tmp

	fit="$(find_dtbo_fit)" || return 1
	command -v dumpimage >/dev/null 2>&1 || return 1

	# Enumerate every fdt-<name> overlay image stored in the FIT.  dumpimage -l
	# renders each as " Image <idx> (fdt-<name>)"; the base is fdt-1, so every
	# other fdt-* image is an overlay the upgrade client can re-request.  Print
	# "<idx> <fdt-name>" pairs for the overlays so both the extraction index
	# and the bare overlay name survive into the loop below.
	list="$(dumpimage -l "$fit" 2>/dev/null | awk '
		$1 == "Image" && $3 ~ /^\(fdt-/ {
			n = $3; gsub(/[()]/, "", n)
			if (n != "fdt-1") print $2" "n
		}')"
	[ -n "$list" ] || return 1

	while read -r idx name; do
		[ -n "$idx" ] || continue
		ovname="${name#fdt-}"
		[ -n "$ovname" ] || continue
		tmp="$(mktemp -t dtbo.XXXXXX.dtbo 2>/dev/null)" || continue
		if dumpimage -T flat_dt -p "$idx" -o "$tmp" "$fit" >/dev/null 2>&1 && [ -s "$tmp" ]; then
			out="${out:+$out,}$ovname:$tmp"
		else
			rm -f "$tmp"
		fi
	done <<EOF
$list
EOF

	[ -n "$out" ] && echo "DTBO=\"$out\"" && return 0
	return 1
}

# Emit a DTBO="name:file,..." assignment describing the device-tree overlays
# applied to the running system, so an upgrade client (owut /
# luci-app-attendedsysupgrade / asu) can re-request the same overlays when
# building the next generated image.  Two build-time strategies are recognised:
#
#  * CASE A - Flatten mode (default for every non-FIT device-tree platform):
#    overlays are merged into the base DTB and recorded in /chosen/openwrt,dtbo
#    (property "overlays" holding the name list); the original blobs are kept at
#    /usr/lib/dtbo/<name>.dtbo, so each recorded name maps straight back to a
#    file.  This works for any bootloader, because the record lives in the
#    device tree itself.
#
#  * CASE B - Bootloader-configured overlays: one or more DTBO offered by the
#    currently booted bootloader config (e.g. a U-Boot FIT on fitblk boards, or
#    the Raspberry Pi firmware parsing /boot/config.txt).  The recovery
#    mechanism is genuinely platform specific, so it is delegated to a
#    per-target platform hook, platform_get_dtbo_list, defined by the target's
#    lib/upgrade/platform.sh.  That file is sourced on demand here because some
#    callers (notably procd's popen) only source common.sh.
#
# Prints nothing and returns 1 when no overlays are in effect.
get_dtbo_list() {
	local name file out= dtbo_dir="/usr/lib/dtbo"
	local chosen="/sys/firmware/device-tree/base/chosen"

	# --- CASE A: overlays flattened into the base DTB at image creation ----
	if [ -e "$chosen/openwrt,dtbo/overlays" ]; then
		for name in $(dt_read_prop "$chosen/openwrt,dtbo/overlays"); do
			file="$dtbo_dir/$name.dtbo"
			[ -f "$file" ] || continue
			out="${out:+$out,}$name:$file"
		done
		if [ -n "$out" ]; then
			echo "DTBO=\"$out\""
			return 0
		fi
		return 1
	fi

	# --- CASE B: overlays offered by the bootloader configuration ----------
	# Load the platform hook on demand (guarded: only if not already defined,
	# e.g. by a caller that already sourced platform.sh) and dispatch to it.
	if ! command -v platform_get_dtbo_list >/dev/null 2>&1; then
		[ -e /lib/upgrade/platform.sh ] && . /lib/upgrade/platform.sh 2>/dev/null
	fi
	if command -v platform_get_dtbo_list >/dev/null 2>&1; then
		platform_get_dtbo_list
		return $?
	fi

	return 1
}
