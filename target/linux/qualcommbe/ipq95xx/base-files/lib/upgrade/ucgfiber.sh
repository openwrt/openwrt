#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Upgrade for the UniFi Cloud Gateway Fiber.
#
# The eMMC holds the stock firmware and two OpenWrt slots, A and B. Each
# slot is two raw partitions: owrt_kernel_<a|b> holds the kernel, and
# owrt_rootfs_<a|b> holds the squashfs root followed by that slot's own
# overlay (fstools rootdisk), where its settings and packages live.
#
# U-Boot boots the slot that the env variable ucg_boot_target names (owrt_a,
# owrt_b or stock). If that slot does not load, it tries the other slot, and
# then stock.
#
# A sysupgrade always writes the slot that is not running. It writes the
# image with the generic eMMC upgrade, makes sure the data is on the eMMC,
# compares it with the image, and only then sets ucg_boot_target to the new
# slot, marked unconfirmed (upgrade_available=1). U-Boot counts every boot of
# an unconfirmed slot in bootcount; after bootlimit boots without a
# confirmation it goes back to the old slot. The new slot confirms itself at
# the end of its boot (ucgfiber_boot_done, called from /etc/init.d/bootcount).
#
# If the upgrade stops before that last step, ucg_boot_target still names the
# running slot, so the next boot starts the old system. The stock firmware's
# partitions are never written.

# the image check refuses a root that leaves less than this for the
# slot's overlay (the writable part behind the squashfs, same partition)
UCGFIBER_OVERLAY_MIN=$((16 * 1024 * 1024))

# prints "z" if the image is gzip-compressed and nothing if it is a plain
# tar, for the tar options of the callers ("tar xzf" or "tar xf")
ucgfiber_gz() { # <image>
	[ "$(dd if="$1" bs=2 count=1 2>/dev/null | hexdump -v -e '2/1 "%02x"')" = 1f8b ] && echo z
}

# prints one file of the image (a tar archive) to stdout, for example
# "sysupgrade-ubnt_ucgfiber/kernel"
ucgfiber_member() { # <image> <member>
	tar x$(ucgfiber_gz "$1")f "$1" "$2" -O 2>/dev/null
}

# prints the image's top directory, "sysupgrade-<board>"; <board> is the
# board the image was built for
ucgfiber_board_dir() { # <image>
	local dir

	dir="$(tar t$(ucgfiber_gz "$1")f "$1" 2>/dev/null |
		grep -m 1 '^sysupgrade-.*/$')" || return 1
	echo "${dir%/}"
}

# prints the slot that runs now (a or b). U-Boot puts
# root=PARTLABEL=owrt_rootfs_a or ..._b on the kernel command line when it
# loads a slot; without it (stock, a RAM boot) this fails.
ucgfiber_running_slot() {
	local w

	for w in $(cat /proc/cmdline); do
		case "$w" in
		root=PARTLABEL=owrt_rootfs_a) echo a; return 0 ;;
		root=PARTLABEL=owrt_rootfs_b) echo b; return 0 ;;
		esac
	done
	return 1
}

# prints the slot a sysupgrade writes: always the one that is not running
ucgfiber_target_slot() {
	case "$(ucgfiber_running_slot)" in
	a) echo b ;;
	b) echo a ;;
	*) return 1 ;;
	esac
}

# prints the device (for example /dev/mmcblk0p9) of the partition with this
# GPT name. Fails if no partition has the name, or if more than one has it
# (for example a USB stick with the same partition names), so that nothing is
# written to the wrong disk.
ucgfiber_find_part() { # <label>
	local u dev found=

	for u in /sys/class/block/*/uevent; do
		grep -qx "PARTNAME=$1" "$u" 2>/dev/null || continue
		[ -z "$found" ] || {
			echo "ucgfiber: more than one partition named $1" >&2
			return 1
		}
		dev="$(sed -n 's/^DEVNAME=//p' "$u")"
		found="/dev/$dev"
	done
	[ -n "$found" ] && [ -b "$found" ] && echo "$found"
}

# prints the size of a partition in bytes
ucgfiber_part_bytes() { # <dev>
	echo $(($(cat "/sys/class/block/${1##*/}/size") * 512))
}

# platform_check_image, before anything is written. Refuses the image unless
# - it was built for this board (directory sysupgrade-ubnt_ucgfiber),
# - its kernel is a FIT image and its root a squashfs,
# - OpenWrt runs from a slot and the other slot's partitions exist,
# - the kernel fits the other slot's kernel partition, and the root leaves at
#   least UCGFIBER_OVERLAY_MIN for the overlay on its root partition.
ucgfiber_check_image() { # <image>
	local img="$1" dir magic target kdev rdev ksize rsize

	dir="$(ucgfiber_board_dir "$img")" || {
		echo "ucgfiber: no sysupgrade-* directory in image" >&2
		return 1
	}
	[ "$dir" = sysupgrade-ubnt_ucgfiber ] || {
		echo "ucgfiber: image is for $dir" >&2
		return 1
	}

	# the first 4 bytes: d00dfeed for a FIT image, "hsqs" for a squashfs
	magic="$(ucgfiber_member "$img" "$dir/kernel" |
		hexdump -v -n 4 -e '4/1 "%02x"')"
	[ "$magic" = d00dfeed ] || {
		echo "ucgfiber: kernel is not a FIT image" >&2
		return 1
	}
	magic="$(ucgfiber_member "$img" "$dir/root" |
		hexdump -v -n 4 -e '4/1 "%02x"')"
	[ "$magic" = 68737173 ] || {
		echo "ucgfiber: root is not a squashfs image" >&2
		return 1
	}

	target="$(ucgfiber_target_slot)" || {
		echo "ucgfiber: not running from an OpenWrt slot (root=PARTLABEL=owrt_rootfs_a/b); install with the installer" >&2
		return 1
	}
	kdev="$(ucgfiber_find_part owrt_kernel_$target)" &&
	rdev="$(ucgfiber_find_part owrt_rootfs_$target)" || {
		echo "ucgfiber: partitions of slot $target not found" >&2
		return 1
	}

	ksize="$(ucgfiber_member "$img" "$dir/kernel" | wc -c)"
	rsize="$(ucgfiber_member "$img" "$dir/root" | wc -c)"
	[ "$ksize" -le "$(ucgfiber_part_bytes "$kdev")" ] || {
		echo "ucgfiber: kernel ($ksize bytes) does not fit $kdev" >&2
		return 1
	}
	# fstools starts the overlay at the next 64 KiB boundary after the squashfs
	[ $(( ((rsize + 65535) / 65536) * 65536 + UCGFIBER_OVERLAY_MIN )) -le "$(ucgfiber_part_bytes "$rdev")" ] || {
		echo "ucgfiber: root ($rsize bytes) leaves no room for the overlay on $rdev" >&2
		return 1
	}
	return 0
}

# makes sure the written data is stored on the eMMC itself. sync hands the
# data to the eMMC, which may still hold it in its own cache and lose it at a
# power cut; an fsync on the partition also tells the eMMC to write that cache
# out. Then the kernel's cached copy is dropped, so that ucgfiber_verify reads
# what is really on the eMMC.
ucgfiber_flush() { # <dev>...
	local d

	for d in "$@"; do
		dd if=/dev/null of="$d" bs=512 count=0 conv=notrunc,fsync 2>/dev/null || {
			echo "ucgfiber: cache flush of $d failed" >&2
			return 1
		}
	done
	echo 3 >/proc/sys/vm/drop_caches
}

# compares the written kernel and root partitions with the kernel and root
# in the image (the partitions are larger: only the image's length counts)
ucgfiber_verify() { # <image> <dir> <kdev> <rdev>
	local m dev n

	for m in kernel root; do
		[ "$m" = kernel ] && dev="$3" || dev="$4"
		n="$(ucgfiber_member "$1" "$2/$m" | wc -c)"
		[ "$n" -gt 0 ] &&
		[ "$(ucgfiber_member "$1" "$2/$m" | sha256sum | cut -d' ' -f1)" = \
		  "$(head -c "$n" "$dev" | sha256sum | cut -d' ' -f1)" ] || {
			echo "ucgfiber: $m on $dev does not match the image" >&2
			return 1
		}
	done
}

# sets ucg_boot_target to the written slot, marked unconfirmed, so that the
# next boot starts it; the last step of every upgrade
ucgfiber_switch() { # <a|b>
	ucgfiber-envset --unconfirmed "owrt_$1" || {
		echo "ucgfiber: slot $1 written but not activated (ucg_boot_target unchanged)" >&2
		return 1
	}
}

# platform_do_upgrade: writes the image into the slot that is not running,
# makes sure it is on the eMMC and compares it with the image. Then it
# switches to the new slot, unless settings are kept: then
# ucgfiber_copy_config copies them first and switches afterwards.
ucgfiber_do_upgrade() { # <image>
	local img="$1" dir target

	UCGFIBER_WRITTEN=
	dir="$(ucgfiber_board_dir "$img")" || return 1
	target="$(ucgfiber_target_slot)" || {
		echo "ucgfiber: not running from an OpenWrt slot" >&2
		return 1
	}
	export EMMC_KERN_DEV="$(ucgfiber_find_part owrt_kernel_$target)"
	export EMMC_ROOT_DEV="$(ucgfiber_find_part owrt_rootfs_$target)"
	[ -b "$EMMC_KERN_DEV" ] && [ -b "$EMMC_ROOT_DEV" ] || {
		echo "ucgfiber: partitions of slot $target not found" >&2
		return 1
	}

	# the generic eMMC upgrade (/lib/upgrade/emmc.sh) zeroes the start of the
	# kernel partition, writes the root, then the kernel; without kept
	# settings it also zeroes the start of the old overlay, so the new slot
	# starts with empty settings
	emmc_do_upgrade "$img"
	sync
	ucgfiber_flush "$EMMC_KERN_DEV" "$EMMC_ROOT_DEV" || return 1
	ucgfiber_verify "$img" "$dir" "$EMMC_KERN_DEV" "$EMMC_ROOT_DEV" || return 1
	UCGFIBER_TARGET="$target"
	UCGFIBER_WRITTEN=1

	# with kept settings, ucgfiber_copy_config switches after copying them
	[ -n "$UPGRADE_BACKUP" ] || ucgfiber_switch "$target"
}

# platform_copy_config (sysupgrade that keeps the settings): writes the
# settings backup behind the new squashfs, where the new slot reads it on its
# first boot, makes sure it is on the eMMC, then switches to the new slot
ucgfiber_copy_config() {
	[ "$UCGFIBER_WRITTEN" = 1 ] || {
		echo "ucgfiber: upgrade not written, settings not copied" >&2
		return 1
	}
	emmc_copy_config || {
		echo "ucgfiber: copying the settings failed, slot $UCGFIBER_TARGET not activated" >&2
		return 1
	}
	sync
	ucgfiber_flush "$EMMC_ROOT_DEV" || return 1
	ucgfiber_switch "$UCGFIBER_TARGET"
}

# runs at the end of every boot (/etc/init.d/bootcount):
# - env not set up for dual boot (no ucg_boot_target): logs a hint to run
#   "ucgfiber-envset --init" and changes nothing
# - ucg_boot_target names the other slot: U-Boot could not load that one and
#   fell back to this one; logs it
# - this slot is unconfirmed (upgrade_available=1): confirms it, so that U-Boot
#   keeps booting it (ucg_boot_target this slot, upgrade_available=0,
#   bootcount=0)
ucgfiber_boot_done() {
	local run want

	run="$(ucgfiber_running_slot)" || return 0
	want="$(fw_printenv -n ucg_boot_target 2>/dev/null)"
	[ -n "$want" ] || {
		logger -t ucgfiber -p daemon.warn \
			"the env is not set up for dual boot: run 'ucgfiber-envset --init'"
		return 0
	}
	[ "$want" = "owrt_$run" ] ||
		logger -t ucgfiber -p daemon.warn \
			"running slot $run, but ucg_boot_target is '$want': U-Boot fell back to this slot"
	[ "$(fw_printenv -n upgrade_available 2>/dev/null)" = 1 ] || return 0
	if ucgfiber-envset ucg_boot_target "owrt_$run" >/dev/null; then
		logger -t ucgfiber "slot $run confirmed"
	else
		logger -t ucgfiber -p daemon.err "slot $run: confirming failed"
		return 1
	fi
}
