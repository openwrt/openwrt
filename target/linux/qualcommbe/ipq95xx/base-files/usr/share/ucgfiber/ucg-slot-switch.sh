#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# On the stock firmware of the UniFi Cloud Gateway Fiber: boot OpenWrt slot
# A or B from the next start on.
#   ucg-slot-switch a|b
# Copied to /opt/ucg-switch by ucgfiber-stockkit on OpenWrt, which also
# adds the link /usr/local/sbin/ucg-slot-switch. Uses Debian's fw_printenv and
# fw_setenv (package libubootenv-tool); when it is missing, offers to
# install it with apt (needs internet) and goes on only after a "y".
# Writes only the U-Boot env: ucg_boot_target=owrt_<slot>,
# upgrade_available=0, bootcount=0. Reboots only when the three read back
# as written.

die() {
	echo "ucg-slot-switch: $*" >&2
	exit 1
}

case "$1" in
	a|A) target=owrt_a ;;
	b|B) target=owrt_b ;;
	*) die "usage: ucg-slot-switch a|b" ;;
esac

if ! command -v fw_setenv >/dev/null; then
	echo "fw_setenv is missing. It comes with the Debian package"
	echo "libubootenv-tool, which apt can install from the internet now"
	echo "(apt-get update, then apt-get install libubootenv-tool)."
	printf "Install it? [y/N] "
	read -r answer
	[ "$answer" = y ] || die "fw_setenv is missing, nothing changed"
	apt-get update && apt-get install -y libubootenv-tool ||
		die "cannot install libubootenv-tool (fw_printenv, fw_setenv)"
fi

# fw_env.config: the MTD partition u-boot-env, 64 KiB env
mtd="$(grep '"u-boot-env"' /proc/mtd | cut -d: -f1)"
[ -n "$mtd" ] || die "no MTD partition u-boot-env in /proc/mtd"
cfg=/tmp/ucg-slot-switch.config
echo "/dev/$mtd 0x0 0x10000 0x10000" >"$cfg"

# The same check and write as "ucgfiber-envset ucg_boot_target" on OpenWrt:
# an env set up for dual boot has ucg_boot_target and ucg_cmd_<target>.
fw_printenv -c "$cfg" ucg_boot_target "ucg_cmd_$target" >/dev/null 2>&1 ||
	die "the env has no ucg_boot_target or no ucg_cmd_$target"

# fw_setenv's input (name=value) and fw_printenv's output for these names
want="ucg_boot_target=$target
upgrade_available=0
bootcount=0"
echo "$want" | fw_setenv -c "$cfg" -s - || die "fw_setenv failed"
got="$(fw_printenv -c "$cfg" ucg_boot_target upgrade_available bootcount)"
[ "$got" = "$want" ] || die "after writing, the env reads: $got"

echo "ucg_boot_target=$target set, rebooting"
reboot
