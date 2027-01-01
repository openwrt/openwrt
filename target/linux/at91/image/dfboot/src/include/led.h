/*
 * (C) Copyright 2006
 * Atmel Nordic AB <www.atmel.com>
 * Ulf Samuelsson <ulf@atmel.com>
 *
 * See file CREDITS for list of people who contributed to this
 * project.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

 #ifndef __LED_H
#define __LED_H

#ifndef	__ASSEMBLY__
extern void	LED_init (void);
extern void	LED_set(unsigned int led);
extern void	red_LED_on(void);
extern void	red_LED_off(void);
extern void	green_LED_on(void);
extern void	green_LED_off(void);
extern void	yellow_LED_on(void);
extern void	yellow_LED_off(void);
extern void	LED_blink(unsigned int led);
#else
	.extern LED_init
	.extern LED_set
	.extern LED_blink
	.extern red_LED_on
	.extern red_LED_off
	.extern yellow_LED_on
	.extern yellow_LED_off
	.extern green_LED_on
	.extern green_LED_off
#endif
#endif
