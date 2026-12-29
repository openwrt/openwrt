/* SPDX-License-Identifier: GPL-2.0-only */

#include "board.h"
#include "globals.h"
#include "gpio.h"
#include "nanoprintf.h"
#include "watchdog.h"

void watchdog_kick(void)
{
	const struct gpio_chip *chip;

	if (WDT_GPIO < 0)
		return;

	chip = board_get_gpio();

	if (!chip || !gpio_mask(chip, WDT_GPIO))
		return;

	gpio_set_value(chip, WDT_GPIO, 1);
	/* Flush the write before timing the high pulse. */
	gpio_get_value(chip, WDT_GPIO);
	/* Allow at least 100 ns on RTL838x (128 cycles at 500 MHz = 256 ns). */
	for (int i = 0; i < 128; i++)
		__asm__ __volatile__("nop" ::: "memory");
	gpio_set_value(chip, WDT_GPIO, 0);
}

void watchdog_init(void)
{
	const struct gpio_chip *chip;

	if (WDT_GPIO < 0)
		return;

	chip = board_get_gpio();

	if (!chip || !gpio_mask(chip, WDT_GPIO)) {
		printf("Watchdog GPIO %d unavailable on this SoC\n", WDT_GPIO);
		return;
	}

	gpio_direction_output(chip, WDT_GPIO, 0);
	watchdog_kick();
}
