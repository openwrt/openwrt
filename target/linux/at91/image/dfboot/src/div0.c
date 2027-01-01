/*
 * (C) Copyright 2002
 * Wolfgang Denk, DENX Software Engineering, wd@denx.de.
 *
 * See file CREDITS for list of people who contributed to this
 * project.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/* Replacement (=dummy) for GNU/Linux division-by zero handler */
void __div0 (void)
{
	while(-1);
}
