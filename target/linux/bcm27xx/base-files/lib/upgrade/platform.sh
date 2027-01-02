. /lib/functions.sh

REQUIRE_IMAGE_METADATA=1

platform_check_image() {
	[ "$#" -gt 1 ] && return 1

	legacy_sdcard_check_image "$1"
}

platform_do_upgrade() {
	legacy_sdcard_do_upgrade "$1"
}

bcm27xx_set_root_part() {
	local root_part

	if [ -f "/boot/partuuid.txt" ]; then
		root_part="PARTUUID=$(cat "/boot/partuuid.txt")-02"
	else
		root_part="/dev/mmcblk0p2"
	fi

	sed -i "s#\broot=[^ ]*#root=${root_part}#g" "/boot/cmdline.txt"
}

platform_copy_config() {
	local partdev

	if export_partdevice partdev 1; then
		mkdir -p /boot
		[ -f /boot/kernel*.img ] || mount -t vfat -o rw,noatime "/dev/$partdev" /boot

		tar -C / -zxvf "$UPGRADE_BACKUP" boot/cmdline.txt boot/config.txt
		bcm27xx_set_root_part

		local backup_tmp="/tmp/backup-update"
		mkdir -p $backup_tmp
		tar -C $backup_tmp -zxvf $UPGRADE_BACKUP
		cp -af /boot/cmdline.txt $backup_tmp/boot/

		local work_dir=$(pwd)
		cd $backup_tmp
		tar -C $backup_tmp -zcvf /boot/$BACKUP_FILE *
		cd $work_dir

		sync
		umount /boot
	fi
}

platform_restore_backup() {
	local TAR_V=$1

	tar -C / -x${TAR_V}zf "$CONF_RESTORE"
	bcm27xx_set_root_part
}

# CASE B recovery hook for bcm27xx: the Raspberry Pi firmware applies overlays
# listed with "dtoverlay=<name>,<params>" lines in /boot/config.txt and
# /boot/distroconfig.txt; the corresponding blobs live in /boot/overlays/<name>.dtbo.
# Recover every applied overlay so an upgrade client can re-request the same
# ones.  Returns 1 (no output) when no overlay blobs are in effect.
platform_get_dtbo_list() {
	local name file out= ov_dir="/boot/overlays"
	local cfg cfg_list=""

	for cfg in /boot/config.txt /boot/distroconfig.txt; do
		[ -f "$cfg" ] && cfg_list="$cfg_list $cfg"
	done
	[ -n "$cfg_list" ] || return 1

	while read -r line; do
		case "$line" in
			dtoverlay=*) ;;
			*) continue ;;
		esac
		name="${line#dtoverlay=}"
		name="${name%%,*}"
		[ -n "$name" ] || continue
		file="$ov_dir/$name.dtbo"
		[ -f "$file" ] || continue
		out="${out:+$out,}$name:$file"
	done <<EOF
$(grep -h '^[[:space:]]*dtoverlay=' $cfg_list 2>/dev/null)
EOF

	[ -n "$out" ] && { echo "DTBO=\"$out\""; return 0; }
	return 1
}
