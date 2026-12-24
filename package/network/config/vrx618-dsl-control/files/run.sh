#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Loads the drivers afresh and starts the daemon. The PMI driver takes its
# setup only once after it was loaded, so every start begins with unloading.
#   run.sh [options of vrx618d]   load the drivers, become the daemon
#   run.sh unload                 only unload the drivers

unload() {
	[ -e /sys/class/dsl_dp/dsl_dp_0/dev_op_cfg_state ] && {
		echo 0 > /sys/class/dsl_dp/dsl_dp_0/dev_op_cfg_state
		sleep 1
	}
	# rmmod takes only one module per call
	for m in dsl_gfast_drv_dp dsl_gfast_drv_pmi dsl_gfast_drv_vrx618_ep; do
		[ -d /sys/module/$m ] && rmmod $m
	done
}

unload
[ "$1" = unload ] && exit 0

modprobe drv_ifxos
if ! modprobe dsl_gfast_drv_vrx618_ep || ! modprobe dsl_gfast_drv_pmi; then
	logger -t vrx618-dsl -p daemon.err "loading the drivers failed"
	exit 1
fi
sleep 1
exec /usr/sbin/vrx618d "$@"
