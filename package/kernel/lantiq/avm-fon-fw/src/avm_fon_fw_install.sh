#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Install the SC14441 firmware needed by kmod-avm-fon.
#
# The two files are proprietary and may not be redistributed, so they are
# not part of OpenWrt. This script extracts them from an official FRITZ!OS
# update image for the FRITZ!Box 7360 SL, checks their MD5 sums and copies
# them to the firmware directory.
#
# Usage: avm_fon_fw_install.sh [-y] [-d dir] [image file | URL]

URL="https://download.avm.de/fritzbox/fritzbox-7360-sl/deutschland/fritz.os/FRITZ.Box_Fon_WLAN_7360_SL.AnnexB.109.06.35.image"
IMAGE="/tmp/FRITZ.Box_Fon_WLAN_7360_SL.AnnexB.109.06.35.image"
FW_DIR="/lib/firmware"

# MD5 of FRITZ!OS images known to contain the files below
KNOWN_IMAGES="
85081183f808f986bb76f141c351e8da 06.35 AnnexB (de)
94cb2f3158e9601b20daaff698769a45 06.32 AnnexB (en-de-es-it-fr)
ef042dd8c347fad0b8d507c60cf46670 06.30 (en-de-es-it-fr)
"

# path inside the FRITZ!OS root file system, MD5
FW_FILES="
lib/modules/dectfw_firstlevel_441.hex c4e6c4f6d310fc75ab7c1269e335ae6c
lib/modules/dectfw_secondlevel_441.hex 8e110f99d698701f27b74a836a41a8b0
"

CUTTER="avm_fon_fw_cutter"
YES=0

die() {
	echo "$*" >&2
	exit 1
}

md5() {
	md5sum "$1" | cut -d" " -f1
}

fw_installed() {
	echo "$FW_FILES" | while read -r path sum; do
		[ -n "$path" ] || continue
		f="$FW_DIR/${path##*/}"
		[ -f "$f" ] && [ "$(md5 "$f")" = "$sum" ] || exit 1
	done
}

while getopts "yd:h" opt; do
	case "$opt" in
	y) YES=1 ;;
	d) FW_DIR="$OPTARG" ;;
	*)
		echo "Usage: $0 [-y] [-d dir] [image file | URL]"
		exit 2
		;;
	esac
done
shift $((OPTIND - 1))

case "$1" in
"") ;;
http://* | https://*) URL="$1"; IMAGE="/tmp/${1##*/}" ;;
*) IMAGE="$1" ;;
esac

if fw_installed; then
	echo "SC14441 firmware already installed in $FW_DIR"
	exit 0
fi

cat <<EOF
The SC14441 firmware is proprietary software of AVM GmbH. It is
extracted from an official FRITZ!OS image for your own use only and
must not be redistributed.
EOF

if [ ! -f "$IMAGE" ]; then
	echo "$IMAGE does not exist."
	if [ "$YES" != 1 ]; then
		printf "Download it from %s ? (y/N) " "$URL"
		read -r answer
		[ "$answer" = "y" ] || die "Please download the image and pass its path."
	fi
	wget -O "$IMAGE" "$URL" || {
		rm -f "$IMAGE"
		die "Download failed"
	}
fi

sum="$(md5 "$IMAGE")"
version="$(echo "$KNOWN_IMAGES" | sed -n "s/^$sum //p")"
if [ -n "$version" ]; then
	echo "Found FRITZ!OS $version"
else
	echo "Unknown image (MD5 $sum), trying anyway"
fi

tmp="$(mktemp -d /tmp/avm-fon-fw.XXXXXX)" || die "mktemp failed"
trap 'rm -rf "$tmp"' EXIT

# shellcheck disable=SC2046
"$CUTTER" -o "$tmp" "$IMAGE" $(echo "$FW_FILES" | cut -d" " -f1) >/dev/null ||
	die "Failed to extract the firmware from $IMAGE"

echo "$FW_FILES" | while read -r path sum; do
	[ -n "$path" ] || continue
	f="$tmp/${path##*/}"
	[ "$(md5 "$f")" = "$sum" ] || die "MD5 mismatch for ${path##*/}"
done || exit 1

mkdir -p "$FW_DIR" || exit 1
echo "$FW_FILES" | while read -r path sum; do
	[ -n "$path" ] || continue
	cp "$tmp/${path##*/}" "$FW_DIR/" || exit 1
	chmod 0644 "$FW_DIR/${path##*/}"
	echo "Installed $FW_DIR/${path##*/}"
done || exit 1

echo "Done. Reboot or reload the avm_fon module to use the firmware."
