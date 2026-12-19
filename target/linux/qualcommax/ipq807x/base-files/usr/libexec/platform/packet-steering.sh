#!/bin/sh
#
# The EDMA hands what it receives to an RX ring for every CPU, picked by
# flow, and each ring is polled on the CPU its interrupt goes to. The stock
# script cannot see that: every port has a single RX queue. So it steers
# everything the ports receive to one CPU, and that CPU then also does all
# the sending those packets set off.
#
# The stock script runs as it always does, for everything else, and the
# ports of the ipq807x-eth driver get no steering afterwards.

packet_steering="$1"
steering_flows="$(uci -q get "network.@globals[0].steering_flows")"
[ "${steering_flows:-0}" -gt 0 ] && opts="-l $steering_flows"

/usr/libexec/network/packet-steering.uc $opts "$packet_steering"

for driver in /sys/class/net/*/device/driver; do
	[ "$(basename "$(readlink "$driver")")" = "ipq807x-eth" ] || continue

	for rps_cpus in "${driver%/device/driver}"/queues/rx-*/rps_cpus; do
		echo 0 > "$rps_cpus"
	done
done
