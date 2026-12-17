/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _DT_BINDINGS_LEDS_REALTEK_RTL8380_H
#define _DT_BINDINGS_LEDS_REALTEK_RTL8380_H

/* Each RTL838x LED uses a single five-bit selector, not a bitmask. */
#define RTL838X_LED_LINK_ACT_1G			10
#define RTL838X_LED_LINK_ACT_100M_10M		15
#define RTL838X_LED_DISABLED			31

#endif
