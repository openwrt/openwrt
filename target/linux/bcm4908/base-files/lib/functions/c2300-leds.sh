# SPDX-License-Identifier: GPL-2.0-only

. /lib/functions/leds.sh
. /lib/functions/network.sh

_c2300_wan_led() {
	local color=amber

	# The two dies share one lens. Let the kernel gate the selected
	# color on carrier, including while WAN is waiting for a lease.
	led_off amber:wan
	led_off blue:wan
	[ -e /var/run/c2300-leds-off ] && return 0
	[ "$(uci -q get system.@system[-1].leds_off)" = 1 ] && return 0

	if network_is_up wan || network_is_up wan6; then
		color=blue
	fi
	led_set_attr "$color:wan" trigger netdev
	led_set_attr "$color:wan" device_name wan
	led_set_attr "$color:wan" link 1
}

c2300_wan_led() {
	# IPv4 and IPv6 hotplug events may arrive together.
	lock /var/lock/c2300-wan-led
	_c2300_wan_led
	lock -u /var/lock/c2300-wan-led
}
