/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _DT_BINDINGS_LEDS_REALTEK_RTL8380_H
#define _DT_BINDINGS_LEDS_REALTEK_RTL8380_H

/* Each LED uses one five-bit selector. */
#define RTL838X_LED_LINK_ACT			0
#define RTL838X_LED_LINK_1G			7
#define RTL838X_LED_LINK_ACT_1G			10
#define RTL838X_LED_LINK_ACT_100M_10M		15
#define RTL838X_LED_DISABLED			31

/* realtek,led-mode */
#define RTL838X_LED_MODE_SERIAL			0
#define RTL838X_LED_MODE_SINGLE_COLOR_SCAN	1
#define RTL838X_LED_MODE_BI_COLOR_SCAN		2

/* realtek,led-combo-mode */
#define RTL838X_LED_COMBO_NONE			0
#define RTL838X_LED_COMBO_PORTS_20_23		1
#define RTL838X_LED_COMBO_PORTS_24_27		2

#endif
