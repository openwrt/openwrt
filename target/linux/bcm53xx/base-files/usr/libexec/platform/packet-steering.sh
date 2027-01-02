#!/bin/sh

# This script replaces the generic one, which then never runs: let it do
# the Wi-Fi interfaces and the rest first, the Ethernet settings below
# override its choices
steering_flows="$(uci -q get network.@globals[0].steering_flows)"
[ "${steering_flows:-0}" -gt 0 ] && opts="-l $steering_flows"
/usr/libexec/network/packet-steering.uc $opts "$1"

packet_steering="$(uci -q get network.@globals[0].packet_steering)"
flow_offloading="$(uci -q get firewall.@defaults[0].flow_offloading)"
flow_offloading_hw="$(uci -q get firewall.@defaults[0].flow_offloading_hw)"

[ "$packet_steering" != 1 ] && {
	echo 0 > /sys/class/net/br-lan/queues/rx-0/rps_cpus
	echo 0 > /sys/class/net/eth0/queues/rx-0/rps_cpus
	exit 0
}

. /lib/functions.sh

# The CPUs other than the one taking the interrupt of $1, as an RPS mask;
# the second CPU when that cannot be read
other_cpus() {
	local irq cpu cpus

	irq="$(awk -v dev="$1" '$NF == dev { sub(":", "", $1); print $1; exit }' /proc/interrupts)"
	cpu="$(cat /proc/irq/$irq/effective_affinity_list 2>/dev/null)"
	cpus="$(grep -c ^processor /proc/cpuinfo)"
	case "$cpu" in
	[0-9]|[0-9][0-9]) printf "%x" $(( ((1 << cpus) - 1) & ~(1 << cpu) )) ;;
	*) echo 2 ;;
	esac
}

case "$(board_name)" in
meraki,mx65)
	# WAN uses the second CPU port (eth0), LAN the first one (eth1): give
	# each its own CPU, RPS on top of that only costs throughput
	for dev in eth0 eth1; do
		echo 0 > /sys/class/net/$dev/queues/rx-0/rps_cpus
	done
	echo 0 > /sys/class/net/br-lan/queues/rx-0/rps_cpus
	irq=$(awk '/ eth0$/ { sub(":", "", $1); print $1 }' /proc/interrupts)
	[ -n "$irq" ] && echo 2 > /proc/irq/$irq/smp_affinity
	exit 0
	;;
esac

if [ ${flow_offloading_hw:-0} -gt 0 ]; then
	# HW offloading
	echo 0 > /sys/class/net/br-lan/queues/rx-0/rps_cpus
	echo 0 > /sys/class/net/eth0/queues/rx-0/rps_cpus
elif [ ${flow_offloading:-0} -gt 0 ]; then
	# SW offloading
	# br-lan setup doesn't seem to matter for offloading case
	# Steer to the CPU the interrupts do not take: on the same CPU RPS
	# only costs throughput
	other_cpus eth0 > /sys/class/net/eth0/queues/rx-0/rps_cpus
else
	# Default
	echo 2 > /sys/class/net/br-lan/queues/rx-0/rps_cpus
	echo 0 > /sys/class/net/eth0/queues/rx-0/rps_cpus
fi
