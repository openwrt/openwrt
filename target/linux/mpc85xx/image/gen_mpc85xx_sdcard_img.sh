#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Based on gen_mvebu_sdcard_img.sh, Copyright (C) 2016 Josua Mayer
#
# Usage: gen_mpc85xx_sdcard_img.sh <outfile> <type1> <size1> <image1> \
#	[<typeN> <sizeN> <imageN>]...
#
# Sizes in MiB. The 4 MiB alignment leaves room for a raw U-Boot image,
# the 128 KiB of zeros after each image wipe an old overlay.

set -e

[ $# -ge 4 ] && [ $((($# - 1) % 3)) -eq 0 ] || {
	echo "usage: $0 <outfile> <type1> <size1> <image1> [<typeN> <sizeN> <imageN>]..." >&2
	exit 1
}

OUTFILE="$1"; shift
ptgen_args=
images=
while [ $# -ge 3 ]; do
	[ -f "$3" ] || {
		echo "$0: $3 is missing" >&2
		exit 1
	}
	[ $(wc -c < "$3") -le $(($2 * 1024 * 1024)) ] || {
		echo "$0: $3 does not fit into $2 MiB" >&2
		exit 1
	}
	ptgen_args="$ptgen_args -t $1 -p $(($2 * 1024 + 256))"
	images="$images $3"
	shift 3
done

dd if=/dev/zero of="$OUTFILE" bs=512 count=1 2>/dev/null
parts=$(ptgen -o "$OUTFILE" -h 16 -s 63 -l 4096 -S "0x$SIGNATURE" $ptgen_args)

write_part() {
	dd if="$1" of="$OUTFILE" bs=512 seek=$(($2 / 512)) conv=notrunc 2>/dev/null
	dd if=/dev/zero of="$OUTFILE" bs=512 count=256 conv=notrunc 2>/dev/null \
		seek=$((($2 + $(wc -c < "$1") + 511) / 512))
}

set -- $parts
for image in $images; do
	write_part "$image" "$1"
	shift 2
done
