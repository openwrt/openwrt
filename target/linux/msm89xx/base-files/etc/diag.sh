#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
. /lib/functions/leds.sh

status_led="red:power"

get_status_led() {
	case "$(board_name)" in
	thwc,ufi003|ufi003,mb-v02)
		status_led="red:power"
		;;
	esac
}

set_state() {
	get_status_led

	case "$1" in
	preinit)
		status_led_blink_preinit
		;;
	failsafe)
		status_led_blink_failsafe
		;;
	preinit_regular)
		status_led_blink_preinit_regular
		;;
	upgrade)
		status_led_blink_preinit_regular
		;;
	done)
		status_led_on
		led_on "green:wan"
		;;
	esac
}
