#!/bin/sh
# Up to 25.12 dnsmasq served DHCPv4 for a "config dhcp" section which has
# no dhcpv4 option. Now no option means "disabled", as it does for odhcpd.
# Say "server" in the sections of a config from before that, once: after
# this, a section without the option is one where it was turned off.

. /lib/functions.sh

[ "$(uci -q get dhcp.migration.dhcpv4_default)" = disabled ] && exit 0

migrate_dhcpv4() {
	local dhcpv4

	config_get dhcpv4 "$1" dhcpv4
	[ -n "$dhcpv4" ] || uci -q set dhcp."$1".dhcpv4="server"
}

# As dnsmasq.init decides it. For odhcpd, no option always meant disabled.
odhcpd_serves_dhcpv4() {
	local maindhcp

	[ -x /usr/sbin/odhcpd ] && [ -x /etc/init.d/odhcpd ] || return 1
	/etc/init.d/odhcpd enabled || return 1
	config_get maindhcp odhcpd maindhcp 0
	[ "$maindhcp" -gt 0 ]
}

config_load dhcp

odhcpd_serves_dhcpv4 || config_foreach migrate_dhcpv4 dhcp

uci -q set dhcp.migration=migration
uci -q set dhcp.migration.dhcpv4_default=disabled
uci -q commit dhcp
exit 0
