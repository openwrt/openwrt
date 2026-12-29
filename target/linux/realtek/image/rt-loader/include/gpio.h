/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _GPIO_H_
#define _GPIO_H_

/* One Otto GPIO bank, accessed with native big-endian MMIO. */
struct gpio_chip {
	unsigned int base;
	unsigned int ngpios;
	unsigned int ports_reversed;
};

unsigned int gpio_mask(const struct gpio_chip *chip, unsigned int gpio);
int gpio_set_value(const struct gpio_chip *chip, unsigned int gpio, int value);
int gpio_get_value(const struct gpio_chip *chip, unsigned int gpio);
int gpio_direction_output(const struct gpio_chip *chip,
			  unsigned int gpio, int value);

#endif
