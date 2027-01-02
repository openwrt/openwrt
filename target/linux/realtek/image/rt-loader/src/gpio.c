/* SPDX-License-Identifier: GPL-2.0-only */

#include "gpio.h"
#include "memory.h"

#define GPIO_REG_DIR		0x08
#define GPIO_REG_DATA		0x0c

/* Use controller-relative offsets as in the device tree. */
unsigned int gpio_mask(const struct gpio_chip *chip, unsigned int gpio)
{
	if (gpio >= chip->ngpios || gpio >= 32)
		return 0;

	/* ABCD has A0 at bit 24. DCBA has A0 at bit 0. */
	return 1U << (chip->ports_reversed ? gpio : (gpio ^ 24U));
}

static void gpio_update(unsigned int reg, unsigned int mask, int value)
{
	unsigned int data = ioread32(reg);

	iowrite32(value ? data | mask : data & ~mask, reg);
}

int gpio_set_value(const struct gpio_chip *chip, unsigned int gpio, int value)
{
	unsigned int mask = gpio_mask(chip, gpio);

	if (!mask)
		return -1;

	gpio_update(chip->base + GPIO_REG_DATA, mask, value);
	return 0;
}

int gpio_get_value(const struct gpio_chip *chip, unsigned int gpio)
{
	unsigned int mask = gpio_mask(chip, gpio);

	if (!mask)
		return -1;

	return !!(ioread32(chip->base + GPIO_REG_DATA) & mask);
}

int gpio_direction_output(const struct gpio_chip *chip,
			  unsigned int gpio, int value)
{
	unsigned int mask = gpio_mask(chip, gpio);

	if (!mask)
		return -1;

	/* Preload the output latch before enabling the driver. */
	gpio_update(chip->base + GPIO_REG_DATA, mask, value);
	gpio_update(chip->base + GPIO_REG_DIR, mask, 1);
	return 0;
}
