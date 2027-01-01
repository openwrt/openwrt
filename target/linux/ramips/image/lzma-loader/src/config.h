/*
 * LZMA compressed kernel loader for Atheros AR7XXX/AR9XXX based boards
 *
 * Copyright (C) 2011 Gabor Juhos <juhosg@openwrt.org>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef _CONFIG_H_
#define _CONFIG_H_

#ifndef CONFIG_FLASH_OFFS
#define CONFIG_FLASH_OFFS	0
#endif

#ifndef CONFIG_FLASH_MAX
#define CONFIG_FLASH_MAX	0
#endif

#ifndef CONFIG_FLASH_STEP
#define CONFIG_FLASH_STEP	0x1000
#endif

#endif /* _CONFIG_H_ */
