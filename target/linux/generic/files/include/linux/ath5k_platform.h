/*
 * Copyright (c) 2008 Atheros Communications Inc.
 * Copyright (c) 2009 Gabor Juhos <juhosg@openwrt.org>
 * Copyright (c) 2009 Imre Kaloz <kaloz@openwrt.org>
 * Copyright (c) 2010 Daniel Golle <daniel.golle@gmail.com>
 *
 * SPDX-License-Identifier: ISC
 */

#ifndef _LINUX_ATH5K_PLATFORM_H
#define _LINUX_ATH5K_PLATFORM_H

#define ATH5K_PLAT_EEP_MAX_WORDS	2048

struct ath5k_platform_data {
	u16 *eeprom_data;
	u8 *macaddr;
};

#endif /* _LINUX_ATH5K_PLATFORM_H */
