#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Generate rawprogram0.xml and an empty patch0.xml for the files in <dir>.
# The GPT images of edl-gpt.py are appended, so that they are written last.
#
# usage: edl-rawprogram.sh <dir> <layout> <disk-sectors> {<file> <label>}...

set -eu

SECTOR=512

die() {
	echo "edl-rawprogram.sh: $*" >&2
	exit 1
}

[ $# -ge 3 ] && [ $(( ($# - 3) % 2 )) -eq 0 ] ||
	die "usage: $0 <dir> <layout> <disk-sectors> {<file> <label>}..."

dir=$1
layout=$2
disk=$3
shift 3

case $disk in
'' | *[!0-9]*) die "invalid disk size '$disk'" ;;
esac
[ -f "$layout" ] || die "$layout not found"

out=$dir/rawprogram0.xml

# file label start-sector sectors partofsingleimage
prog() {
	printf '  <program SECTOR_SIZE_IN_BYTES="%s" file_sector_offset="0" filename="%s" label="%s" num_partition_sectors="%s" partofsingleimage="%s" physical_partition_number="0" readbackverify="false" size_in_KB="%s" sparse="false" start_byte_hex="0x%x" start_sector="%s"/>\n' \
		"$SECTOR" "$1" "$2" "$4" "$5" \
		"$(awk -v c="$4" -v s="$SECTOR" 'BEGIN{printf "%.1f", c*s/1024}')" \
		$(( $3 * SECTOR )) "$3"
}

{
	echo '<?xml version="1.0" ?>'
	echo '<data>'
	while [ $# -ge 2 ]; do
		file=$1
		label=$2
		shift 2

		[ -f "$dir/$file" ] || die "$dir/$file not found"
		read -r start psz <<EOF
$(awk -v n="$label" '$1 ~ /^[0-9]+$/ && $2 == n { print $3, $4; exit }' "$layout")
EOF
		[ -n "${start:-}" ] || die "no partition '$label' in $layout"

		size=$(stat -c %s "$dir/$file")
		cnt=$(( (size + SECTOR - 1) / SECTOR ))
		[ "$cnt" -le "$psz" ] ||
			die "$file needs $cnt sectors, partition '$label' has only $psz"
		prog "$file" "$label" "$start" "$cnt" false
	done
	[ -f "$dir/gpt_backup.bin" ] && [ -f "$dir/gpt_primary.bin" ] ||
		die "gpt_primary.bin or gpt_backup.bin missing in $dir"
	prog gpt_backup.bin BackupGPT $(( disk - 33 )) 33 true
	prog gpt_primary.bin PrimaryGPT 0 34 true
	echo '</data>'
} > "$out"

cat > "$dir/patch0.xml" <<'EOF'
<?xml version="1.0" ?>
<patches>
</patches>
EOF
